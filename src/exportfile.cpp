#include "exportfile.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QStandardPaths>
#include <QtCore/QTemporaryFile>

namespace exportfile {

QString defaultDir()
{
    QString dir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (dir.isEmpty())
        dir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (dir.isEmpty())
        dir = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    return dir;
}

QString safeBaseName(const QString &name, const QString &fallback,
                     const QString &firstExtension, const QString &secondExtension)
{
    QString safe;
    for (QChar c : name) {
        if (c.isLetterOrNumber() || c == QLatin1Char('.') || c == QLatin1Char('_')
                || c == QLatin1Char('-') || c == QLatin1Char(' '))
            safe.append(c);
    }
    safe = safe.trimmed();
    if (safe.endsWith(firstExtension, Qt::CaseInsensitive))
        safe.chop(firstExtension.size());
    else if (safe.endsWith(secondExtension, Qt::CaseInsensitive))
        safe.chop(secondExtension.size());
    return safe.isEmpty() ? fallback : safe;
}

QPair<bool, QString> writeNew(const QString &path, const QByteArray &data)
{
    const QFileInfo target(path);
    if (target.exists() || target.isSymLink())
        return qMakePair(false, QStringLiteral("Файл уже существует: ") + path);
    const QDir directory = target.absoluteDir();
    if (!QDir().mkpath(directory.path()))
        return qMakePair(false, QStringLiteral("Не удалось создать каталог: ") + directory.path());

    // Файл в каталоге назначения. QFile::rename отказывает при занятом имени.
    QTemporaryFile temp(directory.filePath(QStringLiteral(".rutoken-XXXXXX.tmp")));
    if (!temp.open() || temp.write(data) != data.size() || !temp.flush())
        return qMakePair(false, QStringLiteral("Не удалось записать файл: ") + path);
    temp.close();
    if (!temp.rename(path)) {
        if (QFileInfo::exists(path))
            return qMakePair(false, QStringLiteral("Файл уже существует: ") + path);
        return qMakePair(false, QStringLiteral("Не удалось сохранить файл: ") + path);
    }
    temp.setAutoRemove(false);
    return qMakePair(true, QStringLiteral("Сохранено: ") + path);
}

QPair<bool, QString> saveRequest(const QString &pem, const QString &directory, const QString &name)
{
    if (pem.isEmpty())
        return qMakePair(false, QStringLiteral("Нет запроса для сохранения"));
    const QString base = safeBaseName(name, QStringLiteral("request"), QStringLiteral(".csr"),
                                      QStringLiteral(".pem"));
    const QDir dir(directory.trimmed().isEmpty() ? defaultDir() : directory.trimmed());
    return writeNew(dir.filePath(base + QStringLiteral(".csr")), pem.toUtf8());
}

} // namespace exportfile
