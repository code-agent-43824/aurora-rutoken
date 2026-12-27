#ifndef PKCS11_QUERY_H
#define PKCS11_QUERY_H

#include "pkcs11_minimal.h"

#include <QtCore/QByteArray>
#include <QtCore/QVector>

namespace pkcs11 {

QByteArray readByteAttr(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session,
                        CK_OBJECT_HANDLE object, CK_ATTRIBUTE_TYPE type);

// При ошибке любой стадии поиска неполный результат не выдаётся.
bool findObjects(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session,
                 CK_ATTRIBUTE *filter, CK_ULONG count, QVector<CK_OBJECT_HANDLE> &objects);
bool findByClass(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session,
                 CK_OBJECT_CLASS cls, QVector<CK_OBJECT_HANDLE> &objects,
                 const QByteArray &id = QByteArray());

} // namespace pkcs11
#endif
