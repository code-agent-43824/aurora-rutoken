#ifndef EXPORTFILE_H
#define EXPORTFILE_H

#include <QtCore/QByteArray>
#include <QtCore/QPair>
#include <QtCore/QString>

namespace exportfile {

QString defaultDir();
QString safeBaseName(const QString &name, const QString &fallback,
                     const QString &firstExtension, const QString &secondExtension);
QPair<bool, QString> writeNew(const QString &path, const QByteArray &data);
QPair<bool, QString> saveRequest(const QString &pem, const QString &directory,
                                const QString &name);

} // namespace exportfile
#endif
