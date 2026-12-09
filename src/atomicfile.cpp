#include "atomicfile.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

namespace AtomicFile {

QString resolveTarget(const QString &target) {
    const QFileInfo info(target);
    if (info.isSymLink()) {
        const QString canonical = info.canonicalFilePath();
        if (!canonical.isEmpty())
            return canonical;
    }
    return target;
}

QString siblingTempPattern(const QString &target) {
    const QFileInfo info(target);
    const QString name = info.fileName();
    // Leave room for leading "." and trailing ".XXXXXX" within NAME_MAX (255 bytes).
    const QString pattern = QFile::encodeName(name).size() <= 240
        ? QStringLiteral(".%1.XXXXXX").arg(name)
        : QStringLiteral(".signed-XXXXXX.pdf");
    return info.absoluteDir().filePath(pattern);
}

bool syncFile(const QString &path) {
    const QByteArray encoded = QFile::encodeName(path);
    int fd = ::open(encoded.constData(), O_RDWR);
    if (fd < 0)
        fd = ::open(encoded.constData(), O_RDONLY);
    if (fd < 0)
        return false;
    int rc;
    do {
        rc = ::fsync(fd);
    } while (rc != 0 && errno == EINTR);
    const int err = errno;
    ::close(fd);
    return rc == 0 || err == EINVAL || err == EROFS;
}

void syncDirectory(const QString &path) {
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return;
    while (::fsync(fd) != 0 && errno == EINTR) {}
    ::close(fd);
}

bool replace(const QString &tempPath, const QString &resolvedTarget) {
    if (!syncFile(tempPath)) {
        QFile::remove(tempPath);
        return false;
    }

    const QFileInfo targetInfo(resolvedTarget);
    const QFileDevice::Permissions existingPermissions =
        targetInfo.exists() ? QFile::permissions(resolvedTarget) : QFileDevice::Permissions();
    const QFileDevice::Permissions targetPermissions =
        existingPermissions != QFileDevice::Permissions()
            ? existingPermissions
            : (QFileDevice::ReadOwner | QFileDevice::WriteOwner |
               QFileDevice::ReadGroup | QFileDevice::ReadOther);
    QFile::setPermissions(tempPath, targetPermissions);

    if (std::rename(QFile::encodeName(tempPath).constData(),
                    QFile::encodeName(resolvedTarget).constData()) != 0) {
        QFile::remove(tempPath);
        return false;
    }
    syncDirectory(targetInfo.absolutePath());
    return true;
}

}
