// burner-helper -- privileged worker for Linux Image Burner.
//
// This is the ONLY component that runs as root. It is launched through pkexec
// and performs exactly three operations: write an image to a block device,
// verify a written device against an image, and format a device.
//
// Security model
// --------------
//  * No shell is ever invoked, and no temporary files are created. Every
//    external program (parted, mkfs.*) is executed with execv() and an
//    explicit argv, so caller-supplied strings can never be interpreted as
//    code or as shell metacharacters.
//  * Every argument is treated as hostile and re-validated here. The GUI's
//    own checks are a convenience for the user, not a security boundary: this
//    process must be safe even when called directly from a terminal.
//  * The target device is refused unless it is a whole block device from a
//    known-safe namespace AND it holds none of the running system's mounted
//    filesystems or swap areas.
//
// Exit codes: 0 success, 1 usage error, 2 validation refusal, 3 I/O error,
//             4 verification mismatch, 5 cancelled.

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <climits>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/fs.h>
#include <pwd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr int EXIT_USAGE = 1;
constexpr int EXIT_REFUSED = 2;
constexpr int EXIT_IO = 3;
constexpr int EXIT_MISMATCH = 4;
constexpr int EXIT_CANCELLED = 5;

constexpr size_t kChunkSize = 4u * 1024u * 1024u;      // 4 MiB I/O chunks
constexpr off_t kFlushInterval = 16 * 1024 * 1024;     // flush dirty pages every 16 MiB

volatile sig_atomic_t g_cancelled = 0;

// Set only by the --allow-loop-device option, which exists so the write and
// verify paths can be exercised against a file-backed loop device instead of
// real hardware. The GUI never passes it. A loop device is backed by a file,
// so writing one cannot damage a disk -- but a mounted one is still refused,
// because on a typical desktop the loop devices in use belong to snaps.
bool g_allowLoopDevice = false;

void onTerminate(int) { g_cancelled = 1; }

// ---------------------------------------------------------------- utilities

void fail(int code, const std::string &message)
{
    std::fprintf(stderr, "ERROR %s\n", message.c_str());
    std::fflush(stderr);
    std::_Exit(code);
}

void emit(const std::string &line)
{
    std::fprintf(stdout, "%s\n", line.c_str());
    std::fflush(stdout);
}

std::string readSmallFile(const std::string &path)
{
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::string();
    }
    std::string out;
    char buf[4096];
    ssize_t n;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > (1u << 20)) {
            break;
        }
    }
    ::close(fd);
    return out;
}

std::vector<std::string> splitLines(const std::string &text)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            if (start < text.size()) {
                lines.push_back(text.substr(start));
            }
            break;
        }
        lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

std::vector<std::string> splitFields(const std::string &line)
{
    std::vector<std::string> fields;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && line[i] == ' ') {
            ++i;
        }
        size_t start = i;
        while (i < line.size() && line[i] != ' ') {
            ++i;
        }
        if (i > start) {
            fields.push_back(line.substr(start, i - start));
        }
    }
    return fields;
}

// /proc/self/mountinfo and /proc/mounts escape spaces, tabs, newlines and
// backslashes as octal. A mount point containing a space would otherwise be
// matched incorrectly -- or missed entirely, which here means failing to
// notice that the target disk carries a mounted filesystem.
std::string unescapeOctal(const std::string &in)
{
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '\\' && i + 3 < in.size() &&
            in[i + 1] >= '0' && in[i + 1] <= '7' &&
            in[i + 2] >= '0' && in[i + 2] <= '7' &&
            in[i + 3] >= '0' && in[i + 3] <= '7') {
            int value = (in[i + 1] - '0') * 64 + (in[i + 2] - '0') * 8 + (in[i + 3] - '0');
            out.push_back(static_cast<char>(value));
            i += 3;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::string basenameOf(const std::string &path)
{
    size_t pos = path.find_last_of('/');
    return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

// ------------------------------------------------------- argument validation

// Accept only whole-disk device nodes from namespaces we understand. Rejecting
// partitions (sda1), device-mapper nodes, loop devices and anything outside
// /dev removes a large class of "write to the wrong thing" mistakes before the
// system-disk check even runs.
bool isAcceptableDevicePath(const std::string &path)
{
    if (path.rfind("/dev/", 0) != 0 || path.size() > 64) {
        return false;
    }
    const std::string name = path.substr(5);
    if (name.empty() || name.find('/') != std::string::npos ||
        name.find("..") != std::string::npos) {
        return false;
    }

    auto allAlpha = [](const std::string &s) {
        return !s.empty() && s.size() <= 3 &&
               std::all_of(s.begin(), s.end(), [](char c) { return c >= 'a' && c <= 'z'; });
    };
    auto allDigits = [](const std::string &s) {
        return !s.empty() && s.size() <= 4 &&
               std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
    };

    // sdX / vdX / hdX
    if (name.size() > 2 && (name.compare(0, 2, "sd") == 0 || name.compare(0, 2, "vd") == 0 ||
                            name.compare(0, 2, "hd") == 0)) {
        return allAlpha(name.substr(2));
    }
    // mmcblkN
    if (name.rfind("mmcblk", 0) == 0) {
        return allDigits(name.substr(6));
    }
    // loopN, only when explicitly allowed for testing
    if (g_allowLoopDevice && name.rfind("loop", 0) == 0) {
        return allDigits(name.substr(4));
    }
    // nvmeXnY
    if (name.rfind("nvme", 0) == 0) {
        size_t n = name.find('n', 4);
        if (n == std::string::npos) {
            return false;
        }
        return allDigits(name.substr(4, n - 4)) && allDigits(name.substr(n + 1));
    }
    return false;
}

bool isAcceptableLabel(const std::string &label)
{
    if (label.size() > 32) {
        return false;
    }
    for (char c : label) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ' ' || c == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

// ------------------------------------------------------- caller identity

// pkexec exports the uid of the user who authorized this invocation. We use it
// to open the source image as that user rather than as root: otherwise the
// helper would read any root-readable file and copy it to removable media.
// Authorizing this action is not meant to be a way to extract /etc/shadow.
uid_t authorizingUid()
{
    const char *value = ::getenv("PKEXEC_UID");
    if (value == nullptr || *value == '\0') {
        return 0;
    }
    errno = 0;
    char *end = nullptr;
    const unsigned long parsed = std::strtoul(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed == 0 ||
        parsed > 0xFFFFFFFEUL) {
        return 0;
    }
    return static_cast<uid_t>(parsed);
}

// Opens a path with the credentials of the authorizing user, restoring root
// before returning. Returns -1 with errno set, exactly like open().
int openAsUser(const std::string &path, uid_t uid)
{
    gid_t gid = 0;
    if (const struct passwd *pw = ::getpwuid(uid)) {
        gid = pw->pw_gid;
    } else {
        errno = EPERM;
        return -1;
    }

    // Supplementary groups must go before the euid change, while we still
    // have the privilege to set them; otherwise root's groups would grant
    // access the user does not have.
    if (::setgroups(1, &gid) != 0 || ::setresgid(static_cast<gid_t>(-1), gid, 0) != 0 ||
        ::setresuid(static_cast<uid_t>(-1), uid, 0) != 0) {
        fail(EXIT_IO, "cannot assume the calling user's identity");
    }

    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    const int savedErrno = errno;

    // Failing to get root back would leave the rest of the operation running
    // with the wrong credentials; there is no safe way to continue.
    if (::setresuid(static_cast<uid_t>(-1), 0, 0) != 0 ||
        ::setresgid(static_cast<gid_t>(-1), 0, 0) != 0) {
        if (fd >= 0) {
            ::close(fd);
        }
        fail(EXIT_IO, "cannot restore privileges");
    }
    const gid_t rootGroup = 0;
    ::setgroups(1, &rootGroup);

    errno = savedErrno;
    return fd;
}

// --------------------------------------------------- block device topology

std::string kernelNameForRdev(dev_t rdev)
{
    char link[64];
    std::snprintf(link, sizeof(link), "/sys/dev/block/%u:%u",
                  major(rdev), minor(rdev));
    char resolved[PATH_MAX];
    ssize_t n = ::readlink(link, resolved, sizeof(resolved) - 1);
    if (n <= 0) {
        return std::string();
    }
    resolved[n] = '\0';
    return basenameOf(resolved);
}

// Map a block device (possibly a partition, LVM volume, MD array or stacked
// combination of those) to the set of whole disks it ultimately lives on.
// Walking /sys .../slaves is what makes the system-disk check work on LVM and
// dm-crypt installs, where /proc/mounts only ever names /dev/mapper/*.
void collectBaseDisks(const std::string &kernelName, std::set<std::string> &out, int depth = 0)
{
    if (kernelName.empty() || depth > 8 || out.size() > 64) {
        return;
    }

    const std::string sysPath = "/sys/class/block/" + kernelName;

    // Stacked device (dm-*, md*): descend into its backing devices.
    const std::string slavesDir = sysPath + "/slaves";
    bool descended = false;
    if (DIR *dir = ::opendir(slavesDir.c_str())) {
        while (const struct dirent *entry = ::readdir(dir)) {
            const std::string child = entry->d_name;
            if (child == "." || child == "..") {
                continue;
            }
            descended = true;
            collectBaseDisks(child, out, depth + 1);
        }
        ::closedir(dir);
    }
    if (descended) {
        return;
    }

    // Partition: its parent directory in sysfs is the whole disk.
    struct stat st;
    if (::stat((sysPath + "/partition").c_str(), &st) == 0) {
        char resolved[PATH_MAX];
        ssize_t n = ::readlink(sysPath.c_str(), resolved, sizeof(resolved) - 1);
        if (n > 0) {
            resolved[n] = '\0';
            std::string p(resolved);
            size_t last = p.find_last_of('/');
            if (last != std::string::npos && last > 0) {
                out.insert(basenameOf(p.substr(0, last)));
                return;
            }
        }
    }

    out.insert(kernelName);
}

struct MountEntry {
    dev_t rdev = 0;
    std::string mountPoint;
};

std::vector<MountEntry> readMounts()
{
    std::vector<MountEntry> mounts;
    for (const std::string &line : splitLines(readSmallFile("/proc/self/mountinfo"))) {
        // 36 35 98:0 /mnt /mnt rw,noatime - ext3 /dev/root rw,errors=continue
        //  0  1  2    3    4
        std::vector<std::string> fields = splitFields(line);
        if (fields.size() < 5) {
            continue;
        }
        unsigned maj = 0;
        unsigned min = 0;
        if (std::sscanf(fields[2].c_str(), "%u:%u", &maj, &min) != 2) {
            continue;
        }
        MountEntry entry;
        entry.rdev = makedev(maj, min);
        entry.mountPoint = unescapeOctal(fields[4]);
        mounts.push_back(entry);
    }
    return mounts;
}

// Disks that carry a filesystem the running system depends on, or an active
// swap area. Writing to any of these destroys the host.
std::set<std::string> protectedDisks()
{
    static const char *const kCriticalMounts[] = {
        "/", "/boot", "/boot/efi", "/efi", "/usr", "/usr/local", "/var", "/var/log",
        "/etc", "/home", "/opt", "/srv", "/nix", "/nix/store",
    };

    std::set<std::string> disks;

    for (const MountEntry &mount : readMounts()) {
        bool critical = false;
        for (const char *candidate : kCriticalMounts) {
            if (mount.mountPoint == candidate) {
                critical = true;
                break;
            }
        }
        if (!critical) {
            continue;
        }
        const std::string name = kernelNameForRdev(mount.rdev);
        if (!name.empty()) {
            collectBaseDisks(name, disks);
        }
    }

    // Active swap, which /proc/mountinfo does not list.
    const std::vector<std::string> swapLines = splitLines(readSmallFile("/proc/swaps"));
    for (size_t i = 1; i < swapLines.size(); ++i) {
        std::vector<std::string> fields = splitFields(swapLines[i]);
        if (fields.empty() || fields[0].rfind("/dev/", 0) != 0) {
            continue;
        }
        struct stat st;
        if (::stat(unescapeOctal(fields[0]).c_str(), &st) == 0 && S_ISBLK(st.st_mode)) {
            const std::string name = kernelNameForRdev(st.st_rdev);
            if (!name.empty()) {
                collectBaseDisks(name, disks);
            }
        }
    }

    return disks;
}

off_t blockDeviceSize(int fd)
{
    uint64_t bytes = 0;
    if (::ioctl(fd, BLKGETSIZE64, &bytes) != 0) {
        return -1;
    }
    return static_cast<off_t>(bytes);
}

// ------------------------------------------------------------- unmounting

void unmountEverythingOn(const std::string &diskName)
{
    for (const MountEntry &mount : readMounts()) {
        const std::string name = kernelNameForRdev(mount.rdev);
        if (name.empty()) {
            continue;
        }
        std::set<std::string> base;
        collectBaseDisks(name, base);
        if (base.find(diskName) == base.end()) {
            continue;
        }
        emit("STATUS Unmounting " + mount.mountPoint);
        if (::umount2(mount.mountPoint.c_str(), 0) != 0 && errno == EBUSY) {
            ::umount2(mount.mountPoint.c_str(), MNT_DETACH);
        }
    }
}

// ------------------------------------------------------- external programs

std::string findProgram(const std::string &name)
{
    static const char *const kDirs[] = {"/usr/sbin", "/sbin", "/usr/bin", "/bin"};
    for (const char *dir : kDirs) {
        std::string candidate = std::string(dir) + "/" + name;
        struct stat st;
        if (::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
            (st.st_mode & S_IXUSR)) {
            return candidate;
        }
    }
    return std::string();
}

// Run a program with an explicit argv. No shell, so none of the arguments can
// be reinterpreted however they are spelled.
int runProgram(const std::string &program, const std::vector<std::string> &args)
{
    const std::string path = findProgram(program);
    if (path.empty()) {
        std::fprintf(stderr, "ERROR required program not found: %s\n", program.c_str());
        return -1;
    }

    std::vector<char *> argv;
    argv.push_back(const_cast<char *>(path.c_str()));
    for (const std::string &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        char *const envp[] = {const_cast<char *>("PATH=/usr/sbin:/sbin:/usr/bin:/bin"),
                              const_cast<char *>("LC_ALL=C"), nullptr};
        ::execve(path.c_str(), argv.data(), envp);
        std::_Exit(127);
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// ------------------------------------------------------------- operations

struct Target {
    std::string path;
    std::string kernelName;
    int fd = -1;
    off_t size = 0;
};

// Everything that decides whether a device may be touched at all. Shared by
// the real operations and by the read-only "check" subcommand, so what gets
// tested is exactly what gets enforced.
std::string validateTargetDevice(const std::string &devicePath)
{
    if (!isAcceptableDevicePath(devicePath)) {
        fail(EXIT_REFUSED,
             "not an acceptable target device: " + devicePath +
                 " (expected a whole disk such as /dev/sdb)");
    }

    struct stat st;
    if (::stat(devicePath.c_str(), &st) != 0) {
        fail(EXIT_REFUSED, "device does not exist: " + devicePath);
    }
    if (!S_ISBLK(st.st_mode)) {
        fail(EXIT_REFUSED, "not a block device: " + devicePath);
    }

    const std::string kernelName = kernelNameForRdev(st.st_rdev);
    if (kernelName.empty()) {
        fail(EXIT_REFUSED, "cannot resolve device in sysfs: " + devicePath);
    }

    // Refuse partitions even if the name looked like a whole disk.
    if (::access(("/sys/class/block/" + kernelName + "/partition").c_str(), F_OK) == 0) {
        fail(EXIT_REFUSED, "refusing to operate on a partition: " + devicePath);
    }

    const std::set<std::string> critical = protectedDisks();
    if (critical.find(kernelName) != critical.end()) {
        fail(EXIT_REFUSED,
             "refusing to write to " + devicePath +
                 ": it holds a mounted system filesystem or active swap");
    }

    // A loop device is only reached with --allow-loop-device. Never unmount
    // one: the loop devices in use on a desktop are almost always snap mounts,
    // and silently pulling those out from under a running system would be a
    // poor way to repay someone for testing carefully.
    if (kernelName.rfind("loop", 0) == 0) {
        for (const MountEntry &mount : readMounts()) {
            const std::string name = kernelNameForRdev(mount.rdev);
            if (name.empty()) {
                continue;
            }
            std::set<std::string> base;
            collectBaseDisks(name, base);
            if (base.find(kernelName) != base.end()) {
                fail(EXIT_REFUSED, "refusing to touch " + devicePath +
                                       ": it is mounted at " + mount.mountPoint +
                                       " (detach it with losetup -d first)");
            }
        }
    }

    return kernelName;
}

Target openTargetDevice(const std::string &devicePath, bool forWriting)
{
    Target target;
    target.kernelName = validateTargetDevice(devicePath);

    // From here on, use a path rebuilt from the name sysfs gave us rather than
    // the string we were handed. They denote the same device -- validation
    // resolved one into the other -- but the rebuilt one cannot name anything
    // outside /dev whatever the caller passed, and it keeps the argument out
    // of every subsequent file operation.
    target.path = "/dev/" + target.kernelName;

    // Unmount in both cases: after a write the desktop's automounter often
    // grabs the freshly written filesystem, which would then make the
    // verification pass fail to open the device.
    unmountEverythingOn(target.kernelName);

    target.fd = ::open(target.path.c_str(),
                       (forWriting ? (O_WRONLY | O_EXCL) : O_RDONLY) | O_CLOEXEC);
    if (target.fd < 0) {
        // O_EXCL on a block device fails if the kernel considers it in use
        // (mounted, held by device-mapper, ...). That is worth reporting
        // rather than overriding.
        fail(EXIT_IO, std::string("cannot open ") + target.path + ": " + std::strerror(errno) +
                          (errno == EBUSY ? " (device is in use)" : ""));
    }

    // Confirm what we actually opened. Validation inspected the path; this
    // checks the file descriptor, so a device node swapped in between the two
    // cannot turn a validated disk into something else.
    struct stat opened;
    if (::fstat(target.fd, &opened) != 0 || !S_ISBLK(opened.st_mode) ||
        kernelNameForRdev(opened.st_rdev) != target.kernelName) {
        fail(EXIT_REFUSED, "device changed identity while opening it: " + target.path);
    }

    target.size = blockDeviceSize(target.fd);
    if (target.size <= 0) {
        fail(EXIT_IO, "cannot determine size of " + devicePath);
    }
    return target;
}

int openImage(const std::string &imagePath, off_t *sizeOut)
{
    // Only meaningful when we hold root and know who authorized us. Run
    // directly as an ordinary user -- which is how the test suite exercises
    // the refusal paths -- our credentials are already theirs.
    const uid_t caller = authorizingUid();
    const bool dropForOpen = (::geteuid() == 0) && (caller != 0) && (caller != ::geteuid());

    const int fd = dropForOpen ? openAsUser(imagePath, caller)
                               : ::open(imagePath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fail(EXIT_REFUSED, std::string("cannot read image: ") + std::strerror(errno) +
                               (dropForOpen && errno == EACCES
                                    ? " (the image must be readable by you, not only by root)"
                                    : ""));
    }
    struct stat st;
    if (::fstat(fd, &st) != 0) {
        fail(EXIT_IO, "cannot stat image");
    }
    if (!S_ISREG(st.st_mode)) {
        fail(EXIT_REFUSED, "image is not a regular file");
    }
    if (st.st_size <= 0) {
        fail(EXIT_REFUSED, "image is empty");
    }
    *sizeOut = st.st_size;
    return fd;
}

// Compare the first imageSize bytes of an already-open device against the
// image. Returns 0 on match, EXIT_MISMATCH on difference.
int compareImageToDevice(int imageFd, int deviceFd, off_t imageSize)
{
    if (::lseek(imageFd, 0, SEEK_SET) != 0 || ::lseek(deviceFd, 0, SEEK_SET) != 0) {
        fail(EXIT_IO, "cannot rewind for verification");
    }

    emit("TOTAL " + std::to_string(imageSize));
    emit("PHASE verify");
    emit("STATUS Verifying written data");

    std::vector<char> fromImage(kChunkSize);
    std::vector<char> fromDevice(kChunkSize);
    off_t compared = 0;

    auto readFully = [](int fd, char *dst, size_t count, const char *what) {
        size_t done = 0;
        while (done < count) {
            ssize_t n = ::read(fd, dst + done, count - done);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fail(EXIT_IO, std::string("read error on ") + what + ": " + std::strerror(errno));
            }
            if (n == 0) {
                break;
            }
            done += static_cast<size_t>(n);
        }
        return done;
    };

    while (compared < imageSize) {
        if (g_cancelled) {
            emit("CANCELLED");
            return EXIT_CANCELLED;
        }

        const size_t want = static_cast<size_t>(
            std::min<off_t>(static_cast<off_t>(fromImage.size()), imageSize - compared));

        if (readFully(imageFd, fromImage.data(), want, "image") != want ||
            readFully(deviceFd, fromDevice.data(), want, "device") != want) {
            fail(EXIT_IO, "unexpected end of data while verifying");
        }

        if (std::memcmp(fromImage.data(), fromDevice.data(), want) != 0) {
            size_t offset = 0;
            while (offset < want && fromImage[offset] == fromDevice[offset]) {
                ++offset;
            }
            const long long at = static_cast<long long>(compared) + static_cast<long long>(offset);
            emit("MISMATCH " + std::to_string(at));
            std::fprintf(stderr, "ERROR device differs from image at byte %lld\n", at);
            return EXIT_MISMATCH;
        }

        compared += static_cast<off_t>(want);
        emit("PROGRESS " + std::to_string(compared));
    }

    return 0;
}

int doWrite(const std::string &imagePath, const std::string &devicePath, bool verifyAfterWrite)
{
    off_t imageSize = 0;
    const int imageFd = openImage(imagePath, &imageSize);
    Target device = openTargetDevice(devicePath, true);

    if (imageSize > device.size) {
        fail(EXIT_REFUSED, "image is larger than the device");
    }

    emit("TOTAL " + std::to_string(imageSize));
    emit("STATUS Writing image");

    std::vector<char> buffer(kChunkSize);
    off_t written = 0;
    off_t lastFlush = 0;

    while (written < imageSize) {
        if (g_cancelled) {
            ::close(imageFd);
            ::close(device.fd);
            emit("CANCELLED");
            return EXIT_CANCELLED;
        }

        const size_t want = static_cast<size_t>(
            std::min<off_t>(static_cast<off_t>(buffer.size()), imageSize - written));

        size_t filled = 0;
        while (filled < want) {
            ssize_t n = ::read(imageFd, buffer.data() + filled, want - filled);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fail(EXIT_IO, std::string("read error on image: ") + std::strerror(errno));
            }
            if (n == 0) {
                break;
            }
            filled += static_cast<size_t>(n);
        }
        if (filled == 0) {
            break; // image shrank underneath us
        }

        size_t flushed = 0;
        while (flushed < filled) {
            ssize_t n = ::write(device.fd, buffer.data() + flushed, filled - flushed);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fail(EXIT_IO, std::string("write error on device: ") + std::strerror(errno));
            }
            flushed += static_cast<size_t>(n);
        }
        written += static_cast<off_t>(flushed);

        // Push dirty pages out as we go. Without this the page cache absorbs
        // the whole image and the progress we report would be fiction, with
        // the real work happening during a final multi-minute sync.
        if (written - lastFlush >= kFlushInterval) {
            ::sync_file_range(device.fd, lastFlush, written - lastFlush,
                              SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
                                  SYNC_FILE_RANGE_WAIT_AFTER);
            lastFlush = written;
        }

        emit("PROGRESS " + std::to_string(written));
    }

    emit("STATUS Flushing device buffers");
    if (::fsync(device.fd) != 0) {
        fail(EXIT_IO, std::string("fsync failed: ") + std::strerror(errno));
    }

    // Ask the kernel to re-read the partition table so the new layout appears
    // without replugging the device. Best effort: harmless if it fails.
    ::ioctl(device.fd, BLKRRPART, 0);

    if (written != imageSize) {
        fail(EXIT_IO, "short write: " + std::to_string(written) + " of " +
                          std::to_string(imageSize) + " bytes");
    }

    if (::close(device.fd) != 0) {
        fail(EXIT_IO, std::string("error closing device: ") + std::strerror(errno));
    }
    device.fd = -1;

    if (verifyAfterWrite) {
        // Reopen read-only, in the same privileged invocation: asking the user
        // to authenticate a second time just to read back what we wrote is a
        // good way to train them into clicking through prompts. Drop the page
        // cache for the device first so the comparison reads the medium.
        const int readFd = ::open(device.path.c_str(), O_RDONLY | O_CLOEXEC);
        if (readFd < 0) {
            fail(EXIT_IO, std::string("cannot reopen device for verification: ") +
                              std::strerror(errno));
        }
        ::posix_fadvise(readFd, 0, 0, POSIX_FADV_DONTNEED);

        const int rc = compareImageToDevice(imageFd, readFd, imageSize);
        ::close(readFd);
        ::close(imageFd);
        if (rc != 0) {
            return rc;
        }
    } else {
        ::close(imageFd);
    }

    emit("DONE");
    return 0;
}

int doVerify(const std::string &imagePath, const std::string &devicePath)
{
    off_t imageSize = 0;
    const int imageFd = openImage(imagePath, &imageSize);
    Target device = openTargetDevice(devicePath, false);

    if (imageSize > device.size) {
        fail(EXIT_REFUSED, "image is larger than the device");
    }

    ::posix_fadvise(device.fd, 0, 0, POSIX_FADV_DONTNEED);
    const int rc = compareImageToDevice(imageFd, device.fd, imageSize);

    ::close(imageFd);
    ::close(device.fd);
    if (rc != 0) {
        return rc;
    }

    emit("DONE");
    return 0;
}

std::string partitionPathFor(const std::string &devicePath, int number)
{
    const bool endsWithDigit = !devicePath.empty() &&
                               devicePath.back() >= '0' && devicePath.back() <= '9';
    return devicePath + (endsWithDigit ? "p" : "") + std::to_string(number);
}

bool isPowerOfTwo(long long value)
{
    return value > 0 && (value & (value - 1)) == 0;
}

int doFormat(const std::string &devicePath, const std::string &fsType,
             const std::string &scheme, const std::string &label, long long clusterBytes)
{
    if (fsType != "fat32" && fsType != "ntfs" && fsType != "exfat" && fsType != "ext4") {
        fail(EXIT_USAGE, "unsupported filesystem: " + fsType);
    }
    if (scheme != "mbr" && scheme != "gpt") {
        fail(EXIT_USAGE, "unsupported partition scheme: " + scheme);
    }
    if (!isAcceptableLabel(label)) {
        fail(EXIT_REFUSED, "invalid volume label");
    }
    if (clusterBytes != 0 &&
        (!isPowerOfTwo(clusterBytes) || clusterBytes < 512 || clusterBytes > 32 * 1024 * 1024)) {
        fail(EXIT_USAGE, "invalid cluster size: " + std::to_string(clusterBytes));
    }

    Target device = openTargetDevice(devicePath, true);
    // parted and mkfs need the device themselves, so release our exclusive
    // handle now that the validation above has passed.
    ::close(device.fd);
    device.fd = -1;

    emit("STATUS Creating partition table");
    if (runProgram("parted", {"--script", devicePath, "mklabel",
                              scheme == "gpt" ? "gpt" : "msdos"}) != 0) {
        fail(EXIT_IO, "failed to create partition table");
    }

    emit("STATUS Creating partition");
    const std::string partType = (fsType == "ext4") ? "ext4" : "fat32";
    if (runProgram("parted", {"--script", "--align", "optimal", devicePath, "mkpart",
                              scheme == "gpt" ? "data" : "primary", partType, "1MiB",
                              "100%"}) != 0) {
        fail(EXIT_IO, "failed to create partition");
    }

    runProgram("partprobe", {devicePath});
    ::sync();

    const std::string partition = partitionPathFor(devicePath, 1);
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (::access(partition.c_str(), F_OK) == 0) {
            break;
        }
        ::usleep(100 * 1000);
    }
    if (::access(partition.c_str(), F_OK) != 0) {
        fail(EXIT_IO, "partition did not appear: " + partition);
    }

    emit("STATUS Creating filesystem");
    int rc = -1;
    if (fsType == "fat32") {
        std::vector<std::string> args = {"-F", "32"};
        if (!label.empty()) {
            args.push_back("-n");
            args.push_back(label);
        }
        // mkfs.fat -s counts SECTORS per cluster, not bytes. The old GUI
        // handed it a byte count, which mkfs.fat rejects outright.
        if (clusterBytes >= 512) {
            const long long sectors = clusterBytes / 512;
            if (sectors >= 1 && sectors <= 128) {
                args.push_back("-s");
                args.push_back(std::to_string(sectors));
            }
        }
        args.push_back(partition);
        rc = runProgram("mkfs.fat", args);
    } else if (fsType == "ntfs") {
        std::vector<std::string> args = {"-f"};
        if (!label.empty()) {
            args.push_back("-L");
            args.push_back(label);
        }
        if (clusterBytes >= 512 && clusterBytes <= 2 * 1024 * 1024) {
            args.push_back("-c");
            args.push_back(std::to_string(clusterBytes));
        }
        args.push_back(partition);
        rc = runProgram("mkfs.ntfs", args);
    } else if (fsType == "exfat") {
        std::vector<std::string> args;
        if (!label.empty()) {
            args.push_back("-n");
            args.push_back(label);
        }
        if (clusterBytes >= 512) {
            args.push_back("-c");
            args.push_back(std::to_string(clusterBytes));
        }
        args.push_back(partition);
        rc = runProgram("mkfs.exfat", args);
    } else {
        std::vector<std::string> args = {"-F"};
        if (!label.empty()) {
            args.push_back("-L");
            args.push_back(label);
        }
        // ext4 takes a block size, which is limited to 1K/2K/4K.
        if (clusterBytes == 1024 || clusterBytes == 2048 || clusterBytes == 4096) {
            args.push_back("-b");
            args.push_back(std::to_string(clusterBytes));
        }
        args.push_back(partition);
        rc = runProgram("mkfs.ext4", args);
    }

    if (rc != 0) {
        fail(EXIT_IO, "failed to create filesystem");
    }

    ::sync();
    emit("DONE");
    return 0;
}

std::string humanSize(long long bytes)
{
    if (bytes <= 0) {
        return "unknown";
    }
    static const char *const units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.2f %s", value, units[unit]);
    return buffer;
}

// Size in bytes from sysfs, which is world readable. Opening the device to ask
// it directly needs membership of the disk group, so running "check" as an
// ordinary user -- the whole point of the subcommand -- used to report -1.
long long deviceSizeFromSysfs(const std::string &kernelName)
{
    const std::string raw = readSmallFile("/sys/class/block/" + kernelName + "/size");
    if (raw.empty()) {
        return -1;
    }
    errno = 0;
    char *end = nullptr;
    const long long sectors = std::strtoll(raw.c_str(), &end, 10);
    if (errno != 0 || end == raw.c_str() || sectors <= 0) {
        return -1;
    }
    return sectors * 512; // sysfs always reports 512-byte sectors
}

int doCheck(const std::string &devicePath)
{
    const std::string kernelName = validateTargetDevice(devicePath);
    const long long size = deviceSizeFromSysfs(kernelName);

    emit("OK " + kernelName + " " + std::to_string(size) + " (" + humanSize(size) + ")");

    // Say which disks were identified as carrying the running system. If this
    // list is empty, or does not name the disk you booted from, the topology
    // walk has failed on this machine and nothing here should be trusted --
    // which is far more useful to see than an unexplained "OK".
    const std::set<std::string> critical = protectedDisks();
    std::string names;
    for (const std::string &name : critical) {
        names += (names.empty() ? "" : " ") + name;
    }
    emit("INFO this device would be accepted as a target");
    emit("INFO disks refused as carrying the running system: " +
         (names.empty() ? std::string("NONE FOUND -- this is a bug, please report it")
                        : names));
    return 0;
}

void usage()
{
    std::fprintf(stderr,
                 "usage: burner-helper [--allow-loop-device] <command> ...\n"
                 "\n"
                 "       burner-helper write  <image> <device> [--verify]\n"
                 "       burner-helper verify <image> <device>\n"
                 "       burner-helper check  <device>\n"
                 "       burner-helper format <device> <fat32|ntfs|exfat|ext4>"
                 " <mbr|gpt> [label] [cluster-bytes]\n"
                 "\n"
                 "  --allow-loop-device  also accept /dev/loopN as a target, so the write\n"
                 "                       and verify paths can be tested against a\n"
                 "                       file-backed device instead of real hardware.\n"
                 "                       An unmounted loop device only. Not used by the\n"
                 "                       graphical application.\n");
}

} // namespace

// cppcheck-suppress constParameter ; main's signature is fixed by the standard
int main(int argc, char *argv[])
{
    // If the parent (pkexec) is killed -- the user pressing Cancel -- do not
    // keep writing to the device as an orphaned root process.
    ::prctl(PR_SET_PDEATHSIG, SIGTERM);

    struct sigaction sa {};
    sa.sa_handler = onTerminate;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
    ::signal(SIGPIPE, SIG_IGN);

    if (argc >= 2 && std::strcmp(argv[1], "--allow-loop-device") == 0) {
        g_allowLoopDevice = true;
        --argc;
        ++argv;
    }

    if (argc < 2) {
        usage();
        return EXIT_USAGE;
    }

    const std::string command = argv[1];

    if (command == "write" && (argc == 4 || (argc == 5 && std::strcmp(argv[4], "--verify") == 0))) {
        return doWrite(argv[2], argv[3], argc == 5);
    }
    if (command == "verify" && argc == 4) {
        return doVerify(argv[2], argv[3]);
    }
    if (command == "check" && argc == 3) {
        return doCheck(argv[2]);
    }
    if (command == "format" && argc >= 5 && argc <= 7) {
        long long clusterBytes = 0;
        if (argc == 7) {
            errno = 0;
            char *end = nullptr;
            clusterBytes = std::strtoll(argv[6], &end, 10);
            if (errno != 0 || end == argv[6] || *end != '\0' || clusterBytes < 0) {
                fail(EXIT_USAGE, "invalid cluster size argument");
            }
        }
        return doFormat(argv[2], argv[3], argv[4], argc >= 6 ? argv[5] : "", clusterBytes);
    }

    usage();
    return EXIT_USAGE;
}
