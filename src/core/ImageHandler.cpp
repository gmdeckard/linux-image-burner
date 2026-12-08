#include "ImageHandler.h"

#include <QFile>
#include <QFileInfo>
#include <QList>

namespace {

constexpr qint64 kSectorSize = 2048;
constexpr qint64 kPrimaryVolumeDescriptor = 16 * kSectorSize; // 32768
constexpr qint64 kBootRecordDescriptor = 17 * kSectorSize;    // 34816

QByteArray readAt(const QString &path, qint64 offset, qint64 length)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QByteArray();
    }
    if (!file.seek(offset)) {
        return QByteArray();
    }
    return file.read(length);
}

quint32 readLe32(const QByteArray &data, int offset)
{
    if (offset < 0 || offset + 4 > data.size()) {
        return 0;
    }
    const auto *bytes = reinterpret_cast<const quint8 *>(data.constData()) + offset;
    return static_cast<quint32>(bytes[0]) | (static_cast<quint32>(bytes[1]) << 8) |
           (static_cast<quint32>(bytes[2]) << 16) | (static_cast<quint32>(bytes[3]) << 24);
}

struct IsoDirEntry {
    QString name;
    quint32 extent = 0;
    quint32 length = 0;
    bool isDirectory = false;
};

// List one ISO 9660 directory, given the extent and length from its parent's
// directory record. Deliberately bounded: a malformed or hostile image must
// not be able to make this allocate or loop without limit.
QList<IsoDirEntry> listIsoDirectory(const QString &imagePath, quint32 extent, quint32 length)
{
    QList<IsoDirEntry> entries;
    if (extent == 0 || length == 0 || length > 4u * 1024u * 1024u) {
        return entries;
    }

    const QByteArray data =
        readAt(imagePath, static_cast<qint64>(extent) * kSectorSize, length);
    if (data.isEmpty()) {
        return entries;
    }

    int offset = 0;
    while (offset + 33 < data.size() && entries.size() < 4096) {
        const quint8 recordLength = static_cast<quint8>(data.at(offset));
        if (recordLength == 0) {
            // Padding to the end of the sector; skip to the next one.
            const int nextSector = static_cast<int>(((offset / kSectorSize) + 1) * kSectorSize);
            if (nextSector <= offset || nextSector >= data.size()) {
                break;
            }
            offset = nextSector;
            continue;
        }
        if (offset + recordLength > data.size() || recordLength < 33) {
            break;
        }

        const quint8 nameLength = static_cast<quint8>(data.at(offset + 32));
        if (nameLength == 0 || offset + 33 + nameLength > data.size()) {
            offset += recordLength;
            continue;
        }

        IsoDirEntry entry;
        entry.extent = readLe32(data, offset + 2);
        entry.length = readLe32(data, offset + 10);
        entry.isDirectory = (static_cast<quint8>(data.at(offset + 25)) & 0x02) != 0;

        QByteArray rawName = data.mid(offset + 33, nameLength);
        if (rawName.size() == 1 && (rawName.at(0) == '\0' || rawName.at(0) == '\1')) {
            offset += recordLength; // "." and ".."
            continue;
        }
        entry.name = QString::fromLatin1(rawName);
        const int separator = entry.name.indexOf(QLatin1Char(';'));
        if (separator > 0) {
            entry.name = entry.name.left(separator);
        }
        entries.append(entry);

        offset += recordLength;
    }

    return entries;
}

bool isoRootDirectory(const QString &imagePath, quint32 *extent, quint32 *length)
{
    // Root directory record lives at offset 156 of the primary volume
    // descriptor.
    const QByteArray pvd = readAt(imagePath, kPrimaryVolumeDescriptor, 2048);
    if (pvd.size() < 190 || pvd.mid(1, 5) != QByteArrayLiteral("CD001")) {
        return false;
    }
    *extent = readLe32(pvd, 156 + 2);
    *length = readLe32(pvd, 156 + 10);
    return *extent != 0 && *length != 0;
}

// Resolve a slash-separated path inside an ISO, case-insensitively (ISO 9660
// names are upper case, but Joliet and Rock Ridge images vary).
bool isoResolve(const QString &imagePath, const QStringList &components, IsoDirEntry *result)
{
    quint32 extent = 0;
    quint32 length = 0;
    if (!isoRootDirectory(imagePath, &extent, &length)) {
        return false;
    }

    IsoDirEntry current;
    current.extent = extent;
    current.length = length;
    current.isDirectory = true;

    for (const QString &component : components) {
        if (!current.isDirectory) {
            return false;
        }
        bool found = false;
        const QList<IsoDirEntry> entries =
            listIsoDirectory(imagePath, current.extent, current.length);
        for (const IsoDirEntry &entry : entries) {
            if (entry.name.compare(component, Qt::CaseInsensitive) == 0) {
                current = entry;
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }

    if (result) {
        *result = current;
    }
    return true;
}

bool isoPathExists(const QString &imagePath, const QString &path)
{
    const QStringList components = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    return !components.isEmpty() && isoResolve(imagePath, components, nullptr);
}

QStringList isoListDirectory(const QString &imagePath, const QString &path)
{
    QStringList names;
    IsoDirEntry entry;
    const QStringList components = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (!isoResolve(imagePath, components, &entry) || !entry.isDirectory) {
        return names;
    }
    for (const IsoDirEntry &child : listIsoDirectory(imagePath, entry.extent, entry.length)) {
        names << child.name;
    }
    return names;
}

} // namespace

ImageHandler::ImageHandler(QObject *parent)
    : QObject(parent)
{
}

ImageInfo ImageHandler::analyzeImage(const QString &imagePath)
{
    ImageInfo info;
    info.filePath = imagePath;

    const QFileInfo fileInfo(imagePath);
    if (!fileInfo.exists() || !fileInfo.isFile()) {
        info.errorMessage = QStringLiteral("File does not exist");
        emit analysisFinished(info);
        return info;
    }
    if (!fileInfo.isReadable()) {
        info.errorMessage = QStringLiteral("File is not readable");
        emit analysisFinished(info);
        return info;
    }

    info.size = fileInfo.size();
    info.sizeString = formatSize(info.size);
    info.type = detectImageType(imagePath);

    bool analysisSuccess = false;
    switch (info.type) {
    case ImageType::ISO:
        analysisSuccess = analyzeISOImage(imagePath, info);
        break;
    case ImageType::IMG:
        analysisSuccess = analyzeIMGImage(imagePath, info);
        break;
    case ImageType::DMG:
        analysisSuccess = analyzeDMGImage(imagePath, info);
        break;
    case ImageType::VHD:
    case ImageType::VHDX:
    case ImageType::VMDK:
        analysisSuccess = analyzeVHDImage(imagePath, info);
        break;
    case ImageType::Unknown:
        info.errorMessage = QStringLiteral("Unsupported image format");
        break;
    }

    if (analysisSuccess) {
        info.isValid = true;
        info.isBootable = isImageBootable(imagePath);
        info.bootLoaders = detectBootLoaders(imagePath);
        info.architecture = detectArchitecture(imagePath);
    }

    emit analysisFinished(info);
    return info;
}

bool ImageHandler::validateImage(const QString &imagePath)
{
    return QFileInfo(imagePath).isFile() && detectImageType(imagePath) != ImageType::Unknown;
}

ImageType ImageHandler::detectImageType(const QString &imagePath)
{
    // Content first: an extension is a hint, not evidence. (The previous
    // version read 2048 bytes and then tested offset 32769 of that buffer,
    // so the signature check could never match and detection was
    // extension-only.)
    const QByteArray isoMagic = readAt(imagePath, kPrimaryVolumeDescriptor + 1, 5);
    if (isoMagic == QByteArrayLiteral("CD001")) {
        return ImageType::ISO;
    }

    const QByteArray head = readAt(imagePath, 0, 16);
    if (head.startsWith(QByteArrayLiteral("conectix"))) {
        return ImageType::VHD;
    }
    if (head.startsWith(QByteArrayLiteral("vhdxfile"))) {
        return ImageType::VHDX;
    }
    if (head.startsWith(QByteArrayLiteral("KDMV")) ||
        head.startsWith(QByteArrayLiteral("COWD"))) {
        return ImageType::VMDK;
    }

    // DMG keeps its trailer in the last 512 bytes.
    const qint64 size = QFileInfo(imagePath).size();
    if (size > 512 && readAt(imagePath, size - 512, 4) == QByteArrayLiteral("koly")) {
        return ImageType::DMG;
    }

    const QString extension = QFileInfo(imagePath).suffix().toLower();
    if (extension == QStringLiteral("iso")) {
        return ImageType::ISO;
    }
    if (extension == QStringLiteral("img") || extension == QStringLiteral("raw") ||
        extension == QStringLiteral("bin")) {
        return ImageType::IMG;
    }
    if (extension == QStringLiteral("dmg")) {
        return ImageType::DMG;
    }
    if (extension == QStringLiteral("vhd")) {
        return ImageType::VHD;
    }
    if (extension == QStringLiteral("vhdx")) {
        return ImageType::VHDX;
    }
    if (extension == QStringLiteral("vmdk")) {
        return ImageType::VMDK;
    }

    // A raw disk image need not carry any recognisable header beyond its
    // partition table.
    if (readAt(imagePath, 510, 2) == QByteArray::fromHex("55AA")) {
        return ImageType::IMG;
    }

    return ImageType::Unknown;
}

QString ImageHandler::imageTypeToString(ImageType type)
{
    switch (type) {
    case ImageType::ISO:
        return QStringLiteral("ISO");
    case ImageType::IMG:
        return QStringLiteral("IMG");
    case ImageType::DMG:
        return QStringLiteral("DMG");
    case ImageType::VHD:
        return QStringLiteral("VHD");
    case ImageType::VHDX:
        return QStringLiteral("VHDX");
    case ImageType::VMDK:
        return QStringLiteral("VMDK");
    case ImageType::Unknown:
        break;
    }
    return QStringLiteral("Unknown");
}

QStringList ImageHandler::getSupportedExtensions()
{
    return {QStringLiteral("*.iso"), QStringLiteral("*.img"), QStringLiteral("*.raw"),
            QStringLiteral("*.dmg"), QStringLiteral("*.vhd"), QStringLiteral("*.vhdx"),
            QStringLiteral("*.vmdk")};
}

bool ImageHandler::isImageBootable(const QString &imagePath)
{
    switch (detectImageType(imagePath)) {
    case ImageType::ISO:
        return hasElToritoBootRecord(imagePath) || hasEFIBootloader(imagePath) ||
               hasMBRBootloader(imagePath);
    case ImageType::IMG:
        return hasMBRBootloader(imagePath);
    default:
        return false;
    }
}

QString ImageHandler::getImageLabel(const QString &imagePath)
{
    if (detectImageType(imagePath) != ImageType::ISO) {
        return QString();
    }

    // Volume identifier: 32 bytes at offset 40 of the primary volume
    // descriptor, space padded.
    const QByteArray raw = readAt(imagePath, kPrimaryVolumeDescriptor + 40, 32);
    return QString::fromLatin1(raw).trimmed();
}

QString ImageHandler::getImageFileSystem(const QString &imagePath)
{
    switch (detectImageType(imagePath)) {
    case ImageType::ISO:
        return QStringLiteral("ISO 9660");
    case ImageType::IMG:
        return detectRawFileSystem(imagePath);
    default:
        return QString();
    }
}

QStringList ImageHandler::detectBootLoaders(const QString &imagePath)
{
    QStringList bootLoaders;
    if (detectImageType(imagePath) != ImageType::ISO) {
        if (hasMBRBootloader(imagePath)) {
            bootLoaders << QStringLiteral("MBR");
        }
        return bootLoaders;
    }

    if (isoPathExists(imagePath, QStringLiteral("/isolinux")) ||
        isoPathExists(imagePath, QStringLiteral("/boot/isolinux"))) {
        bootLoaders << QStringLiteral("ISOLINUX");
    }
    if (isoPathExists(imagePath, QStringLiteral("/syslinux"))) {
        bootLoaders << QStringLiteral("SYSLINUX");
    }
    if (isoPathExists(imagePath, QStringLiteral("/boot/grub")) ||
        isoPathExists(imagePath, QStringLiteral("/boot/grub2"))) {
        bootLoaders << QStringLiteral("GRUB");
    }
    if (hasEFIBootloader(imagePath)) {
        bootLoaders << QStringLiteral("EFI");
    }
    if (hasElToritoBootRecord(imagePath) && bootLoaders.isEmpty()) {
        bootLoaders << QStringLiteral("El Torito");
    }
    return bootLoaders;
}

QString ImageHandler::detectArchitecture(const QString &imagePath)
{
    if (detectImageType(imagePath) != ImageType::ISO) {
        return QString();
    }

    // The EFI boot file name encodes the architecture it was built for.
    const QStringList efiDirs = {QStringLiteral("/EFI/BOOT"), QStringLiteral("/EFI/boot"),
                                 QStringLiteral("/efi/boot")};
    for (const QString &dir : efiDirs) {
        const QStringList entries = isoListDirectory(imagePath, dir);
        for (const QString &entry : entries) {
            const QString upper = entry.toUpper();
            if (upper.startsWith(QStringLiteral("BOOTX64"))) {
                return QStringLiteral("x86_64");
            }
            if (upper.startsWith(QStringLiteral("BOOTIA32"))) {
                return QStringLiteral("i386");
            }
            if (upper.startsWith(QStringLiteral("BOOTAA64"))) {
                return QStringLiteral("aarch64");
            }
            if (upper.startsWith(QStringLiteral("BOOTARM"))) {
                return QStringLiteral("ARM");
            }
            if (upper.startsWith(QStringLiteral("BOOTRISCV64"))) {
                return QStringLiteral("riscv64");
            }
        }
    }
    return QString();
}

QString ImageHandler::formatSize(qint64 bytes)
{
    static const char *const units[] = {"B", "KB", "MB", "GB", "TB"};
    double size = static_cast<double>(bytes);
    int unitIndex = 0;
    while (size >= 1024.0 && unitIndex < 4) {
        size /= 1024.0;
        ++unitIndex;
    }
    return QStringLiteral("%1 %2")
        .arg(size, 0, 'f', unitIndex == 0 ? 0 : 2)
        .arg(QLatin1String(units[unitIndex]));
}

bool ImageHandler::isImageFile(const QString &filePath)
{
    return detectImageType(filePath) != ImageType::Unknown;
}

bool ImageHandler::analyzeISOImage(const QString &imagePath, ImageInfo &info)
{
    const QByteArray pvd = readAt(imagePath, kPrimaryVolumeDescriptor, 2048);
    if (pvd.size() < 190 || pvd.mid(1, 5) != QByteArrayLiteral("CD001")) {
        info.errorMessage = QStringLiteral("Not a valid ISO 9660 image");
        return false;
    }

    info.label = getImageLabel(imagePath);
    info.fileSystem = QStringLiteral("ISO 9660");
    return true;
}

bool ImageHandler::analyzeIMGImage(const QString &imagePath, ImageInfo &info)
{
    info.fileSystem = detectRawFileSystem(imagePath);
    if (info.fileSystem.isEmpty()) {
        info.fileSystem = QStringLiteral("Raw disk image");
    }
    return true;
}

bool ImageHandler::analyzeDMGImage(const QString &imagePath, ImageInfo &info)
{
    Q_UNUSED(imagePath)
    info.fileSystem = QStringLiteral("HFS+/APFS");
    // Writing an Apple disk image to a USB stick with dd does not produce
    // anything bootable, so say so rather than implying it will work.
    info.errorMessage = QStringLiteral("DMG images are not supported as burn sources");
    return false;
}

bool ImageHandler::analyzeVHDImage(const QString &imagePath, ImageInfo &info)
{
    Q_UNUSED(imagePath)
    info.fileSystem = QStringLiteral("Virtual disk");
    info.errorMessage = QStringLiteral(
        "Virtual disk images (VHD/VHDX/VMDK) must be converted to a raw image first, "
        "for example with \"qemu-img convert -O raw\"");
    return false;
}

bool ImageHandler::hasEFIBootloader(const QString &imagePath)
{
    return isoPathExists(imagePath, QStringLiteral("/EFI"));
}

bool ImageHandler::hasElToritoBootRecord(const QString &imagePath)
{
    // Boot record volume descriptor, sector 17: type 0, "CD001", then the
    // El Torito identifier.
    const QByteArray descriptor = readAt(imagePath, kBootRecordDescriptor, 71);
    if (descriptor.size() < 39 || descriptor.mid(1, 5) != QByteArrayLiteral("CD001")) {
        return false;
    }
    return descriptor.mid(7, 23) == QByteArrayLiteral("EL TORITO SPECIFICATION");
}

bool ImageHandler::hasMBRBootloader(const QString &imagePath)
{
    return readAt(imagePath, 510, 2) == QByteArray::fromHex("55AA");
}

QString ImageHandler::detectRawFileSystem(const QString &imagePath)
{
    const QByteArray boot = readAt(imagePath, 0, 1024);

    if (boot.size() >= 11 && boot.mid(3, 8) == QByteArrayLiteral("NTFS    ")) {
        return QStringLiteral("NTFS");
    }
    if (boot.size() >= 11 && boot.mid(3, 8) == QByteArrayLiteral("EXFAT   ")) {
        return QStringLiteral("exFAT");
    }
    if (boot.size() >= 90 && boot.mid(82, 8) == QByteArrayLiteral("FAT32   ")) {
        return QStringLiteral("FAT32");
    }
    if (boot.size() >= 62 && boot.mid(54, 5) == QByteArrayLiteral("FAT16")) {
        return QStringLiteral("FAT16");
    }
    if (boot.size() >= 62 && boot.mid(54, 5) == QByteArrayLiteral("FAT12")) {
        return QStringLiteral("FAT12");
    }

    // ext2/3/4 superblock magic lives at offset 1080.
    if (readAt(imagePath, 1080, 2) == QByteArray::fromHex("53EF")) {
        return QStringLiteral("ext2/3/4");
    }
    if (readAt(imagePath, 65536, 8) == QByteArrayLiteral("_BHRfS_M")) {
        return QStringLiteral("btrfs");
    }
    if (readAt(imagePath, 512, 8) == QByteArrayLiteral("EFI PART")) {
        return QStringLiteral("GPT partitioned");
    }
    if (boot.size() >= 512 && boot.mid(510, 2) == QByteArray::fromHex("55AA")) {
        return QStringLiteral("MBR partitioned");
    }

    return QString();
}
