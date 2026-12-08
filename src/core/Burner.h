#ifndef BURNER_H
#define BURNER_H

#include <QDateTime>
#include <QObject>
#include <QProcess>
#include <QString>

enum class PartitionScheme {
    MBR,
    GPT
};

enum class FileSystem {
    FAT32,
    NTFS,
    exFAT,
    ext4
};

struct BurnOptions {
    QString imagePath;
    QString devicePath;
    PartitionScheme partitionScheme = PartitionScheme::MBR;
    FileSystem fileSystem = FileSystem::FAT32;
    QString volumeLabel;
    bool verifyAfterBurn = false;
    int clusterSize = 0;
};

// Drives the privileged helper (burner-helper) through pkexec.
//
// Nothing here runs a shell, builds a command line as text, or writes a
// script to disk: the helper is executed with an explicit argument vector, so
// an image path or volume label can never be interpreted as a command. All
// device-level work -- unmounting, the write itself, verification and
// formatting -- happens inside the helper, which re-validates every argument
// and refuses to touch a disk carrying a mounted system filesystem.
//
// Every operation is asynchronous. No method here blocks the GUI thread.
class Burner : public QObject
{
    Q_OBJECT

public:
    explicit Burner(QObject *parent = nullptr);
    ~Burner() override;

    void burnImage(const BurnOptions &options);
    void formatDevice(const QString &devicePath, FileSystem fs, const QString &label = QString(),
                      PartitionScheme scheme = PartitionScheme::MBR, int clusterSize = 0);
    void verifyBurn(const QString &imagePath, const QString &devicePath);

    void cancel();

    bool isBusy() const { return m_process != nullptr; }
    bool isCancelled() const { return m_isCancelled; }

    // Absolute path of the privileged helper, or an empty string if it is not
    // installed. Exposed so the UI can warn early instead of at burn time.
    static QString helperPath();
    static QString pkexecPath();

signals:
    void progressChanged(int percentage);
    void speedChanged(const QString &speed);
    void statusChanged(const QString &status);
    void timeRemainingChanged(const QString &timeRemaining);
    void burnStarted();
    void burnFinished(bool success, const QString &message);
    void verificationStarted();
    void verificationFinished(bool success, const QString &message);
    void error(const QString &message);

private slots:
    void onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onProcessError(QProcess::ProcessError processError);
    void onProcessOutput();
    void onProcessStderr();

private:
    enum class Operation {
        None,
        Write,
        Verify,
        // A write that was asked to read the device back afterwards. The same
        // privileged invocation does both, so the user authenticates once.
        VerifyAfterWrite,
        Format
    };

    bool startHelper(Operation operation, const QStringList &arguments);
    void handleHelperLine(const QString &line);
    void resetProgress();
    void finishOperation(bool success, const QString &message);
    void cleanUpProcess();

    static QString formatSpeed(double bytesPerSecond);
    static QString formatTimeRemaining(qint64 bytesRemaining, double bytesPerSecond);

    QProcess *m_process = nullptr;
    Operation m_operation = Operation::None;
    BurnOptions m_currentOptions;
    QString m_pendingStderr;
    QString m_stdoutBuffer;
    QString m_helperError;

    bool m_isCancelled = false;
    bool m_sawDone = false;

    qint64 m_totalBytes = 0;
    qint64 m_bytesProcessed = 0;
    qint64 m_lastSampleBytes = 0;
    QDateTime m_lastSampleTime;
};

#endif // BURNER_H
