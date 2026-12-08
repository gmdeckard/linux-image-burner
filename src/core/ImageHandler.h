#ifndef IMAGEHANDLER_H
#define IMAGEHANDLER_H

#include <QObject>
#include <QString>
#include <QStringList>

enum class ImageType {
    Unknown,
    ISO,
    IMG,
    DMG,
    VHD,
    VHDX,
    VMDK
};

struct ImageInfo {
    QString filePath;
    ImageType type = ImageType::Unknown;
    qint64 size = 0;
    QString sizeString;
    bool isBootable = false;
    QString label;
    QString fileSystem;
    QString architecture;
    QStringList bootLoaders;
    bool isValid = false;
    QString errorMessage;
};

// Reads image metadata by parsing the image itself.
//
// Nothing here mounts anything. The previous implementation ran
// "mount -o loop,ro" up to five times per image, which required root (so it
// silently reported every image as non-bootable for a normal user) and froze
// the window while it worked. ISO 9660 volume descriptors, the El Torito boot
// record and the root directory are parsed directly instead.
class ImageHandler : public QObject
{
    Q_OBJECT

public:
    explicit ImageHandler(QObject *parent = nullptr);

    ImageInfo analyzeImage(const QString &imagePath);
    bool validateImage(const QString &imagePath);

    static ImageType detectImageType(const QString &imagePath);
    static QString imageTypeToString(ImageType type);
    static QStringList getSupportedExtensions();

    bool isImageBootable(const QString &imagePath);
    QString getImageLabel(const QString &imagePath);
    QString getImageFileSystem(const QString &imagePath);
    QStringList detectBootLoaders(const QString &imagePath);
    QString detectArchitecture(const QString &imagePath);

    static QString formatSize(qint64 bytes);
    static bool isImageFile(const QString &filePath);

signals:
    void analysisProgress(int percentage);
    void analysisFinished(const ImageInfo &info);

private:
    bool analyzeISOImage(const QString &imagePath, ImageInfo &info);
    bool analyzeIMGImage(const QString &imagePath, ImageInfo &info);
    bool analyzeDMGImage(const QString &imagePath, ImageInfo &info);
    bool analyzeVHDImage(const QString &imagePath, ImageInfo &info);

    bool hasEFIBootloader(const QString &imagePath);
    bool hasElToritoBootRecord(const QString &imagePath);
    bool hasMBRBootloader(const QString &imagePath);

    static QString detectRawFileSystem(const QString &imagePath);
};

#endif // IMAGEHANDLER_H
