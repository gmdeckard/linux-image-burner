#include "Burner.h"

#include "../utils/Validation.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFileInfo>
#include <QStandardPaths>

#ifndef BURNER_HELPER_PATH
#define BURNER_HELPER_PATH "/usr/libexec/linux-image-burner/burner-helper"
#endif

namespace {

QString fileSystemToHelperName(FileSystem fs)
{
    switch (fs) {
    case FileSystem::FAT32:
        return QStringLiteral("fat32");
    case FileSystem::NTFS:
        return QStringLiteral("ntfs");
    case FileSystem::exFAT:
        return QStringLiteral("exfat");
    case FileSystem::ext4:
        return QStringLiteral("ext4");
    }
    return QStringLiteral("fat32");
}

} // namespace

Burner::Burner(QObject *parent)
    : QObject(parent)
{
}

Burner::~Burner()
{
    if (m_process) {
        m_process->disconnect(this);
        if (m_process->state() != QProcess::NotRunning) {
            m_process->terminate();
            if (!m_process->waitForFinished(3000)) {
                m_process->kill();
                m_process->waitForFinished(1000);
            }
        }
    }
}

QString Burner::helperPath()
{
    // Installed location first, then alongside the running binary so a
    // development build can be pointed at a locally built helper.
    const QStringList candidates = {
        QStringLiteral(BURNER_HELPER_PATH),
        QCoreApplication::applicationDirPath() + QStringLiteral("/burner-helper"),
    };

    for (const QString &candidate : candidates) {
        QFileInfo info(candidate);
        if (info.isFile() && info.isExecutable()) {
            return info.absoluteFilePath();
        }
    }
    return QString();
}

QString Burner::pkexecPath()
{
    const QStringList candidates = {QStringLiteral("/usr/bin/pkexec"),
                                    QStringLiteral("/bin/pkexec")};
    for (const QString &candidate : candidates) {
        if (QFileInfo(candidate).isExecutable()) {
            return candidate;
        }
    }
    // Fall back to a PATH lookup, but only accept an absolute result.
    const QString found = QStandardPaths::findExecutable(QStringLiteral("pkexec"));
    return QFileInfo(found).isAbsolute() ? found : QString();
}

void Burner::resetProgress()
{
    m_totalBytes = 0;
    m_bytesProcessed = 0;
    m_lastSampleBytes = 0;
    m_lastSampleTime = QDateTime();
    m_sawDone = false;
    m_helperError.clear();
    m_stdoutBuffer.clear();
    m_pendingStderr.clear();
}

bool Burner::startHelper(Operation operation, const QStringList &arguments)
{
    if (m_process) {
        emit error(QStringLiteral("Another operation is already in progress"));
        return false;
    }

    const QString helper = helperPath();
    if (helper.isEmpty()) {
        emit error(QStringLiteral(
            "The privileged helper is not installed.\n\n"
            "Expected it at %1.\nRun \"sudo ./install.sh\" to install it.")
                       .arg(QStringLiteral(BURNER_HELPER_PATH)));
        return false;
    }

    const QString pkexec = pkexecPath();
    if (pkexec.isEmpty()) {
        emit error(QStringLiteral("pkexec was not found. Install the polkit package "
                                  "(policykit-1 on Debian/Ubuntu)."));
        return false;
    }

    resetProgress();
    m_isCancelled = false;
    m_operation = operation;

    m_process = new QProcess(this);
    m_process->setProgram(pkexec);
    m_process->setArguments(QStringList{helper} + arguments);

    connect(m_process, &QProcess::readyReadStandardOutput, this, &Burner::onProcessOutput);
    connect(m_process, &QProcess::readyReadStandardError, this, &Burner::onProcessStderr);
    connect(m_process, &QProcess::errorOccurred, this, &Burner::onProcessError);
    connect(m_process, &QProcess::finished, this, &Burner::onProcessFinished);

    emit statusChanged(QStringLiteral("Requesting administrator privileges..."));

    // Deliberately asynchronous: waiting for the process to start would freeze
    // the window for as long as the authentication dialog is on screen. The
    // helper's own STATUS lines take over from here.
    m_process->start();
    return true;
}

void Burner::burnImage(const BurnOptions &options)
{
    if (m_process) {
        emit error(QStringLiteral("Burn operation already in progress"));
        return;
    }

    // The helper repeats all of these checks; doing them here too turns a
    // refusal into a readable message instead of a failed privileged call.
    const QString imageError = Validation::getImageValidationError(options.imagePath);
    if (!imageError.isEmpty()) {
        emit error(imageError);
        return;
    }
    const QString deviceError = Validation::getDeviceValidationError(options.devicePath);
    if (!deviceError.isEmpty()) {
        emit error(deviceError);
        return;
    }
    if (!Validation::isImageFitsOnDevice(options.imagePath, options.devicePath)) {
        emit error(QStringLiteral("The image is larger than the selected device"));
        return;
    }

    m_currentOptions = options;

    QStringList arguments{QStringLiteral("write"), options.imagePath, options.devicePath};
    if (options.verifyAfterBurn) {
        arguments << QStringLiteral("--verify");
    }

    if (!startHelper(Operation::Write, arguments)) {
        return;
    }

    emit burnStarted();
}

void Burner::formatDevice(const QString &devicePath, FileSystem fs, const QString &label,
                          PartitionScheme scheme, int clusterSize)
{
    if (m_process) {
        emit error(QStringLiteral("Another operation is already in progress"));
        return;
    }

    const QString deviceError = Validation::getDeviceValidationError(devicePath);
    if (!deviceError.isEmpty()) {
        emit error(deviceError);
        return;
    }

    QStringList arguments{QStringLiteral("format"), devicePath, fileSystemToHelperName(fs),
                          scheme == PartitionScheme::GPT ? QStringLiteral("gpt")
                                                         : QStringLiteral("mbr"),
                          label};
    if (clusterSize > 0) {
        arguments << QString::number(clusterSize);
    }

    if (!startHelper(Operation::Format, arguments)) {
        return;
    }

    emit burnStarted();
}

void Burner::verifyBurn(const QString &imagePath, const QString &devicePath)
{
    if (m_process) {
        emit error(QStringLiteral("Another operation is already in progress"));
        return;
    }

    if (!startHelper(Operation::Verify,
                     QStringList{QStringLiteral("verify"), imagePath, devicePath})) {
        return;
    }

    emit verificationStarted();
}

void Burner::cancel()
{
    if (!m_process) {
        return;
    }

    m_isCancelled = true;
    emit statusChanged(QStringLiteral("Cancelling..."));

    // Terminating pkexec takes the helper down with it: the helper sets
    // PR_SET_PDEATHSIG, so it stops writing instead of being orphaned as a
    // root process with an open handle on the device.
    m_process->terminate();
    if (!m_process->waitForFinished(2000)) {
        m_process->kill();
    }
}

void Burner::onProcessOutput()
{
    if (!m_process) {
        return;
    }

    m_stdoutBuffer += QString::fromUtf8(m_process->readAllStandardOutput());

    int newline;
    while ((newline = m_stdoutBuffer.indexOf('\n')) >= 0) {
        const QString line = m_stdoutBuffer.left(newline).trimmed();
        m_stdoutBuffer.remove(0, newline + 1);
        if (!line.isEmpty()) {
            handleHelperLine(line);
        }
    }

    // Guard against a runaway producer that never emits a newline.
    if (m_stdoutBuffer.size() > 64 * 1024) {
        m_stdoutBuffer.clear();
    }
}

void Burner::onProcessStderr()
{
    if (!m_process) {
        return;
    }

    const QString text = QString::fromUtf8(m_process->readAllStandardError());
    m_pendingStderr += text;
    if (m_pendingStderr.size() > 16 * 1024) {
        m_pendingStderr = m_pendingStderr.right(16 * 1024);
    }

    // The helper reports refusals as "ERROR <message>" on stderr.
    for (const QString &line : text.split('\n', Qt::SkipEmptyParts)) {
        const QString trimmed = line.trimmed();
        if (trimmed.startsWith(QStringLiteral("ERROR "))) {
            m_helperError = trimmed.mid(6);
        }
    }
}

void Burner::handleHelperLine(const QString &line)
{
    const int space = line.indexOf(' ');
    const QString keyword = space < 0 ? line : line.left(space);
    const QString value = space < 0 ? QString() : line.mid(space + 1);

    if (keyword == QStringLiteral("TOTAL")) {
        m_totalBytes = value.toLongLong();
        m_bytesProcessed = 0;
        m_lastSampleBytes = 0;
        m_lastSampleTime = QDateTime();
        emit progressChanged(0);
        return;
    }

    if (keyword == QStringLiteral("PHASE")) {
        if (value == QStringLiteral("verify")) {
            m_operation = Operation::VerifyAfterWrite;
            emit verificationStarted();
        }
        return;
    }

    if (keyword == QStringLiteral("PROGRESS")) {
        bool ok = false;
        const qint64 bytes = value.toLongLong(&ok);
        if (!ok || bytes < m_bytesProcessed) {
            return;
        }
        m_bytesProcessed = bytes;

        if (m_totalBytes > 0) {
            emit progressChanged(static_cast<int>((m_bytesProcessed * 100) / m_totalBytes));
        }

        const QDateTime now = QDateTime::currentDateTime();
        if (!m_lastSampleTime.isValid()) {
            m_lastSampleTime = now;
            m_lastSampleBytes = m_bytesProcessed;
            return;
        }

        const qint64 elapsedMs = m_lastSampleTime.msecsTo(now);
        if (elapsedMs >= 500) {
            const qint64 delta = m_bytesProcessed - m_lastSampleBytes;
            if (delta > 0) {
                const double bytesPerSecond = static_cast<double>(delta) / (elapsedMs / 1000.0);
                emit speedChanged(formatSpeed(bytesPerSecond));
                emit timeRemainingChanged(
                    formatTimeRemaining(m_totalBytes - m_bytesProcessed, bytesPerSecond));
            }
            m_lastSampleTime = now;
            m_lastSampleBytes = m_bytesProcessed;
        }
        return;
    }

    if (keyword == QStringLiteral("STATUS")) {
        emit statusChanged(value);
        return;
    }

    if (keyword == QStringLiteral("MISMATCH")) {
        m_helperError =
            QStringLiteral("The device does not match the image (first difference at byte %1)")
                .arg(value);
        return;
    }

    if (keyword == QStringLiteral("CANCELLED")) {
        m_isCancelled = true;
        return;
    }

    if (keyword == QStringLiteral("DONE")) {
        m_sawDone = true;
        if (m_totalBytes > 0) {
            emit progressChanged(100);
        }
        return;
    }
}

void Burner::onProcessError(QProcess::ProcessError processError)
{
    if (processError != QProcess::FailedToStart) {
        return; // finished() reports everything else.
    }

    const Operation operation = m_operation;
    cleanUpProcess();

    const QString message = QStringLiteral("Failed to start pkexec. Is polkit installed?");
    if (operation == Operation::Verify) {
        emit verificationFinished(false, message);
    } else {
        emit error(message);
        emit burnFinished(false, message);
    }
}

void Burner::onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    const Operation operation = m_operation;
    const bool crashed = (exitStatus == QProcess::CrashExit);
    const bool cancelled = m_isCancelled;
    const bool sawDone = m_sawDone;
    QString helperError = m_helperError;
    const QString stderrTail = m_pendingStderr.trimmed();

    cleanUpProcess();

    if (cancelled) {
        finishOperation(false, QStringLiteral("Operation cancelled. The device is now in an "
                                              "incomplete state and should be rewritten."));
        return;
    }

    if (helperError.isEmpty() && exitCode != 0) {
        switch (exitCode) {
        case 126:
        case 127:
            helperError = QStringLiteral("Authorization was declined or the helper could not be "
                                         "executed.");
            break;
        default:
            helperError = stderrTail.isEmpty()
                              ? QStringLiteral("The helper exited with code %1").arg(exitCode)
                              : stderrTail;
            break;
        }
    }

    const bool success = (exitCode == 0) && !crashed && sawDone && helperError.isEmpty();

    if (operation == Operation::Verify || operation == Operation::VerifyAfterWrite) {
        emit verificationFinished(success, success ? QStringLiteral("Verification successful")
                                                   : helperError);
        return;
    }

    if (!success) {
        finishOperation(false, helperError);
        return;
    }

    finishOperation(true, operation == Operation::Format
                              ? QStringLiteral("Device formatted successfully")
                              : QStringLiteral("Image written successfully"));
}

void Burner::finishOperation(bool success, const QString &message)
{
    if (!success && !message.isEmpty()) {
        emit statusChanged(QStringLiteral("Failed"));
    }
    emit burnFinished(success, message);
}

void Burner::cleanUpProcess()
{
    m_operation = Operation::None;
    if (m_process) {
        m_process->disconnect(this);
        m_process->deleteLater();
        m_process = nullptr;
    }
}

QString Burner::formatSpeed(double bytesPerSecond)
{
    static const char *const units[] = {"B/s", "KB/s", "MB/s", "GB/s"};
    int unitIndex = 0;
    double value = bytesPerSecond;
    while (value >= 1024.0 && unitIndex < 3) {
        value /= 1024.0;
        ++unitIndex;
    }
    return QStringLiteral("%1 %2").arg(value, 0, 'f', 2).arg(QLatin1String(units[unitIndex]));
}

QString Burner::formatTimeRemaining(qint64 bytesRemaining, double bytesPerSecond)
{
    if (bytesPerSecond <= 0 || bytesRemaining <= 0) {
        return QStringLiteral("--:--");
    }

    const qint64 totalSeconds = static_cast<qint64>(bytesRemaining / bytesPerSecond);
    const qint64 hours = totalSeconds / 3600;
    const qint64 minutes = (totalSeconds % 3600) / 60;
    const qint64 seconds = totalSeconds % 60;

    if (hours > 0) {
        return QStringLiteral("%1:%2:%3")
            .arg(hours)
            .arg(minutes, 2, 10, QLatin1Char('0'))
            .arg(seconds, 2, 10, QLatin1Char('0'));
    }
    return QStringLiteral("%1:%2").arg(minutes).arg(seconds, 2, 10, QLatin1Char('0'));
}
