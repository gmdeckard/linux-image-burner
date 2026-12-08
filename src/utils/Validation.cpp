#include "Validation.h"
#include "Utils.h"
#include "../core/ImageHandler.h"
#include "../core/FileSystemManager.h"
#include <QFileInfo>
#include <QFile>
#include <QProcess>
#include <QDir>
#include <QTextStream>
#include <QStorageInfo>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QDir>
#include <QSet>

#include <sys/stat.h>
#include <sys/sysmacros.h>

namespace {

// /proc/mounts and /proc/self/mountinfo escape spaces, tabs, newlines and
// backslashes as octal. Leaving them escaped means a mount point containing a
// space is matched incorrectly -- or not at all, which here would mean failing
// to notice that the target disk holds a mounted filesystem.
QString unescapeMountField(const QString &field)
{
    QString out;
    out.reserve(field.size());
    for (int i = 0; i < field.size(); ++i) {
        if (field.at(i) == QLatin1Char('\\') && i + 3 < field.size()) {
            bool ok = false;
            const int value = field.mid(i + 1, 3).toInt(&ok, 8);
            if (ok) {
                out.append(QChar(value));
                i += 3;
                continue;
            }
        }
        out.append(field.at(i));
    }
    return out;
}

// Kernel name ("sda", "dm-0", "nvme0n1p2") for a device node.
QString kernelNameForPath(const QString &devicePath)
{
    struct stat st;
    if (::stat(devicePath.toLocal8Bit().constData(), &st) != 0 || !S_ISBLK(st.st_mode)) {
        return QString();
    }
    const QString link = QStringLiteral("/sys/dev/block/%1:%2")
                             .arg(major(st.st_rdev))
                             .arg(minor(st.st_rdev));
    const QString resolved = QFileInfo(link).symLinkTarget();
    return resolved.isEmpty() ? QString() : QFileInfo(resolved).fileName();
}

QString kernelNameForDevNumber(const QString &majorMinor)
{
    const QString resolved =
        QFileInfo(QStringLiteral("/sys/dev/block/") + majorMinor).symLinkTarget();
    return resolved.isEmpty() ? QString() : QFileInfo(resolved).fileName();
}

// Resolve a block device to the whole disks it ultimately lives on, walking
// through device-mapper and MD layers. This is what makes the system-disk
// check work on LVM and LUKS installs, where /proc/mounts only ever names
// /dev/mapper/* and digit-stripping the name yields nothing useful.
void collectBaseDisks(const QString &kernelName, QSet<QString> &out, int depth = 0)
{
    if (kernelName.isEmpty() || depth > 8 || out.size() > 64) {
        return;
    }

    const QString sysPath = QStringLiteral("/sys/class/block/") + kernelName;

    const QDir slaves(sysPath + QStringLiteral("/slaves"));
    if (slaves.exists()) {
        const QStringList children = slaves.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        if (!children.isEmpty()) {
            for (const QString &child : children) {
                collectBaseDisks(child, out, depth + 1);
            }
            return;
        }
    }

    if (QFileInfo::exists(sysPath + QStringLiteral("/partition"))) {
        const QString resolved = QFileInfo(sysPath).symLinkTarget();
        if (!resolved.isEmpty()) {
            const QString parent = QFileInfo(resolved).dir().dirName();
            if (!parent.isEmpty()) {
                out.insert(parent);
                return;
            }
        }
    }

    out.insert(kernelName);
}

struct MountRecord {
    QString majorMinor;
    QString mountPoint;
};

QList<MountRecord> readMountInfo()
{
    QList<MountRecord> records;
    QFile file(QStringLiteral("/proc/self/mountinfo"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return records;
    }

    QTextStream stream(&file);
    while (!stream.atEnd()) {
        const QStringList fields = stream.readLine().split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (fields.size() < 5) {
            continue;
        }
        records.append({fields.at(2), unescapeMountField(fields.at(4))});
    }
    return records;
}

bool isCriticalMountPoint(const QString &mountPoint)
{
    static const QStringList kCritical = {
        QStringLiteral("/"),         QStringLiteral("/boot"),     QStringLiteral("/boot/efi"),
        QStringLiteral("/efi"),      QStringLiteral("/usr"),      QStringLiteral("/usr/local"),
        QStringLiteral("/var"),      QStringLiteral("/var/log"),  QStringLiteral("/etc"),
        QStringLiteral("/home"),     QStringLiteral("/opt"),      QStringLiteral("/srv"),
        QStringLiteral("/nix"),      QStringLiteral("/nix/store"),
    };
    return kCritical.contains(mountPoint);
}

} // namespace

bool Validation::isValidImageFile(const QString &filePath)
{
    return checkImageFileExists(filePath) &&
           checkImageFileReadable(filePath) &&
           checkImageFileSize(filePath) &&
           isValidImageFormat(filePath);
}

// Only formats that can actually be written to a device byte for byte. DMG,
// VHD, VHDX and VMDK are recognised for reporting purposes, but copying one
// raw onto a stick does not produce anything usable, so they are not accepted
// as burn sources.
bool Validation::isValidImageFormat(const QString &filePath)
{
    const ImageType type = ImageHandler::detectImageType(filePath);
    return type == ImageType::ISO || type == ImageType::IMG;
}

bool Validation::isImageAccessible(const QString &filePath)
{
    return checkImageFileExists(filePath) && checkImageFileReadable(filePath);
}

QString Validation::getImageValidationError(const QString &filePath)
{
    if (!checkImageFileExists(filePath)) {
        return "Image file does not exist";
    }
    
    if (!checkImageFileReadable(filePath)) {
        return "Image file is not readable (check permissions)";
    }
    
    if (!checkImageFileSize(filePath)) {
        return "Image file is empty, truncated, or implausibly large";
    }
    
    if (!isValidImageFormat(filePath)) {
        const ImageType type = ImageHandler::detectImageType(filePath);
        if (type != ImageType::Unknown) {
            return QStringLiteral("%1 images cannot be written directly to a device. "
                                  "Convert the image to a raw disk image first, for "
                                  "example with \"qemu-img convert -O raw\".")
                .arg(ImageHandler::imageTypeToString(type));
        }
        return "Unrecognised image format (expected an ISO 9660 or raw disk image)";
    }
    
    return QString(); // No error
}

bool Validation::isValidDevice(const QString &devicePath)
{
    return checkDeviceExists(devicePath) &&
           checkDeviceBlockDevice(devicePath) &&
           isWholeDisk(devicePath) &&
           !isSystemDisk(devicePath);
}

bool Validation::isDeviceWritable(const QString &devicePath)
{
    // For regular users, we can't check device writability directly
    // The actual write permission will be handled by pkexec during burning
    // For now, assume removable devices are writable if they exist
    return QFileInfo(devicePath).exists();
}

bool Validation::isDeviceRemovable(const QString &devicePath)
{
    const QString deviceName = kernelNameForPath(devicePath);
    if (deviceName.isEmpty()) {
        return false;
    }
    const QString removablePath = QStringLiteral("/sys/class/block/%1/removable").arg(deviceName);
    
    QFile removableFile(removablePath);
    if (removableFile.open(QIODevice::ReadOnly)) {
        QString removable = QString::fromUtf8(removableFile.readAll()).trimmed();
        return removable == "1";
    }
    
    return false;
}

bool Validation::isDeviceSafeToWrite(const QString &devicePath)
{
    // A mounted target is not disqualifying: the privileged helper unmounts it
    // before writing. Carrying part of the running system is.
    return isWholeDisk(devicePath) && !isSystemDisk(devicePath);
}

bool Validation::isWholeDisk(const QString &devicePath)
{
    const QString name = kernelNameForPath(devicePath);
    if (name.isEmpty()) {
        return false;
    }
    return !QFileInfo::exists(QStringLiteral("/sys/class/block/%1/partition").arg(name));
}

QString Validation::getDeviceValidationError(const QString &devicePath)
{
    if (!checkDeviceExists(devicePath)) {
        return "Device does not exist";
    }
    
    if (!checkDeviceBlockDevice(devicePath)) {
        return "Not a valid block device";
    }
    
    if (!isWholeDisk(devicePath)) {
        return "Not a whole disk. Select the device itself (for example /dev/sdb), "
               "not a partition (/dev/sdb1)";
    }
    
    if (isSystemDisk(devicePath)) {
        return "Refusing to write to this device: it carries a mounted system "
               "filesystem or active swap";
    }
    
    return QString(); // No error
}

bool Validation::isValidFileSystemType(const QString &fsType)
{
    QStringList supported = getSupportedFileSystemTypes();
    return supported.contains(fsType, Qt::CaseInsensitive);
}

bool Validation::isValidVolumeLabel(const QString &fsType, const QString &label)
{
    return FileSystemManager::isValidVolumeLabel(fsType, label);
}

bool Validation::isValidClusterSize(const QString &fsType, int clusterSize)
{
    return FileSystemManager::isValidClusterSize(fsType, clusterSize);
}

bool Validation::isFileSystemCompatible(const QString &fsType, qint64 deviceSize)
{
    FileSystemInfo info = FileSystemManager::getFileSystemInfo(fsType);
    return info.maxVolumeSize >= deviceSize;
}

bool Validation::isValidSize(qint64 size)
{
    return size > 0 && size < (1024LL * 1024 * 1024 * 1024 * 1024); // < 1PB
}

bool Validation::isImageFitsOnDevice(const QString &imagePath, const QString &devicePath)
{
    qint64 imageSize = Utils::getFileSize(imagePath);
    
    const QString deviceName = kernelNameForPath(devicePath);
    if (deviceName.isEmpty()) {
        return false;
    }
    
    QFile sizeFile(QStringLiteral("/sys/class/block/%1/size").arg(deviceName));
    if (sizeFile.open(QIODevice::ReadOnly)) {
        const QString sizeStr = QString::fromUtf8(sizeFile.readAll()).trimmed();
        const qint64 deviceSize = sizeStr.toLongLong() * 512; // sysfs reports 512-byte sectors
        
        return deviceSize > 0 && isImageFitsOnDevice(imageSize, deviceSize);
    }
    
    return false;
}

bool Validation::isImageFitsOnDevice(qint64 imageSize, qint64 deviceSize)
{
    return imageSize <= deviceSize;
}

// The application itself never needs to be root; privileged work is handed to
// the helper through pkexec. What matters is that polkit is present.
bool Validation::hasRequiredPermissions()
{
    return !QStandardPaths::findExecutable(QStringLiteral("pkexec")).isEmpty();
}

bool Validation::canAccessDevice(const QString &devicePath)
{
    return QFileInfo(devicePath).exists();
}

bool Validation::canWriteToDevice(const QString &devicePath)
{
    // For regular users, we can't check device writability directly
    // The actual write permission will be handled by pkexec during burning
    // For now, assume devices are writable if they exist
    return QFileInfo(devicePath).exists();
}

bool Validation::isSystemDisk(const QString &devicePath)
{
    const QString name = kernelNameForPath(devicePath);
    if (name.isEmpty()) {
        // Unknown topology: refuse rather than guess.
        return true;
    }

    QSet<QString> targetDisks;
    collectBaseDisks(name, targetDisks);

    const QStringList systemDisks = getSystemDisks();
    for (const QString &candidate : systemDisks) {
        if (targetDisks.contains(candidate)) {
            return true;
        }
    }
    return false;
}

bool Validation::isMountedDevice(const QString &devicePath)
{
    const QString name = kernelNameForPath(devicePath);
    if (name.isEmpty()) {
        return false;
    }

    for (const MountRecord &record : readMountInfo()) {
        const QString mountedName = kernelNameForDevNumber(record.majorMinor);
        if (mountedName.isEmpty()) {
            continue;
        }
        QSet<QString> base;
        collectBaseDisks(mountedName, base);
        if (base.contains(name)) {
            return true;
        }
    }
    return false;
}

bool Validation::hasImportantData(const QString &devicePath)
{
    // This is a simplified check - in practice, you might want to 
    // check for specific file types or directory structures
    Q_UNUSED(devicePath)
    return false;
}

QStringList Validation::getWarnings(const QString &devicePath)
{
    QStringList warnings;
    
    if (isMountedDevice(devicePath)) {
        warnings << "Device is currently mounted and will be unmounted";
    }
    
    if (!isDeviceRemovable(devicePath)) {
        warnings << "Device is NOT removable - make sure this is really the "
                    "device you mean to erase";
    }
    
    if (hasImportantData(devicePath)) {
        warnings << "Device may contain important data";
    }
    
    return warnings;
}

bool Validation::validateBurnOptions(const QString &imagePath, const QString &devicePath,
                                    const QString &fsType, const QString &label)
{
    // Every check whose failure getBurnOptionsErrors() can report must also be
    // enforced here: this is the gate the Start button actually consults.
    return isValidImageFile(imagePath) &&
           isValidDevice(devicePath) &&
           isDeviceSafeToWrite(devicePath) &&
           isValidFileSystemType(fsType) &&
           isValidVolumeLabel(fsType, label) &&
           isImageFitsOnDevice(imagePath, devicePath);
}

QStringList Validation::getBurnOptionsErrors(const QString &imagePath, const QString &devicePath,
                                            const QString &fsType, const QString &label)
{
    QStringList errors;
    
    QString imageError = getImageValidationError(imagePath);
    if (!imageError.isEmpty()) {
        errors << imageError;
    }
    
    QString deviceError = getDeviceValidationError(devicePath);
    if (!deviceError.isEmpty()) {
        errors << deviceError;
    }
    
    if (!isValidFileSystemType(fsType)) {
        errors << "Invalid file system type: " + fsType;
    }
    
    if (!isValidVolumeLabel(fsType, label)) {
        errors << "Invalid volume label for " + fsType + " file system";
    }
    
    if (!isImageFitsOnDevice(imagePath, devicePath)) {
        errors << "Image is too large for the selected device";
    }
    
    return errors;
}

QStringList Validation::getSupportedImageFormats()
{
    return {"ISO", "IMG"};
}

QStringList Validation::getSupportedFileSystemTypes()
{
    return {"FAT32", "NTFS", "exFAT", "ext4"};
}

bool Validation::isFormatSupported(const QString &format)
{
    QStringList supported = getSupportedImageFormats();
    return supported.contains(format, Qt::CaseInsensitive);
}

bool Validation::checkImageFileExists(const QString &filePath)
{
    return QFileInfo(filePath).exists() && QFileInfo(filePath).isFile();
}

bool Validation::checkImageFileReadable(const QString &filePath)
{
    return QFileInfo(filePath).isReadable();
}

bool Validation::checkImageFileSize(const QString &filePath)
{
    const qint64 size = QFileInfo(filePath).size();
    return size >= 512 && size < (2048LL * 1024 * 1024 * 1024); // 512 B .. 2 TB
}

bool Validation::checkDeviceExists(const QString &devicePath)
{
    return QFileInfo(devicePath).exists();
}

bool Validation::checkDeviceBlockDevice(const QString &devicePath)
{
    return Utils::isBlockDevice(devicePath);
}

bool Validation::checkDevicePermissions(const QString &devicePath)
{
    // For regular users, we can't check device permissions directly
    // The actual permission check will be handled by pkexec during burning
    // For now, assume devices are accessible if they exist
    return QFileInfo(devicePath).exists();
}

// Kernel names ("sda", "nvme0n1") of the disks that carry a mounted system
// filesystem or an active swap area.
QStringList Validation::getSystemDisks()
{
    QSet<QString> disks;

    for (const MountRecord &record : readMountInfo()) {
        if (!isCriticalMountPoint(record.mountPoint)) {
            continue;
        }
        collectBaseDisks(kernelNameForDevNumber(record.majorMinor), disks);
    }

    // Swap is not listed in mountinfo.
    QFile swaps(QStringLiteral("/proc/swaps"));
    if (swaps.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QTextStream stream(&swaps);
        stream.readLine(); // header
        while (!stream.atEnd()) {
            const QStringList fields =
                stream.readLine().split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (fields.isEmpty() || !fields.at(0).startsWith(QStringLiteral("/dev/"))) {
                continue;
            }
            collectBaseDisks(kernelNameForPath(unescapeMountField(fields.at(0))), disks);
        }
    }

    return QStringList(disks.begin(), disks.end());
}

QStringList Validation::getMountedDevices()
{
    QStringList mountedDevices;
    
    QFile mounts("/proc/mounts");
    if (mounts.open(QIODevice::ReadOnly)) {
        QTextStream stream(&mounts);
        while (!stream.atEnd()) {
            QString line = stream.readLine();
            QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            
            if (!parts.isEmpty()) {
                const QString device = unescapeMountField(parts.at(0));
                if (device.startsWith(QStringLiteral("/dev/"))) {
                    mountedDevices << device;
                }
            }
        }
    }
    
    return mountedDevices;
}
