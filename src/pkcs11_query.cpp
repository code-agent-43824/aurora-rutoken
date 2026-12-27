#include "pkcs11_query.h"

#include <climits>

namespace pkcs11 {

QByteArray readByteAttr(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session,
                        CK_OBJECT_HANDLE object, CK_ATTRIBUTE_TYPE type)
{
    CK_ATTRIBUTE attr = {type, nullptr, 0};
    if (!fns || !fns->C_GetAttributeValue
            || fns->C_GetAttributeValue(session, object, &attr, 1) != CKR_OK
            || attr.ulValueLen == 0 || attr.ulValueLen > INT_MAX)
        return QByteArray();

    QByteArray bytes(static_cast<int>(attr.ulValueLen), '\0');
    attr.pValue = bytes.data();
    if (fns->C_GetAttributeValue(session, object, &attr, 1) != CKR_OK
            || attr.ulValueLen > static_cast<CK_ULONG>(bytes.size()))
        return QByteArray();
    bytes.truncate(static_cast<int>(attr.ulValueLen));
    return bytes;
}

bool findObjects(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session,
                 CK_ATTRIBUTE *filter, CK_ULONG count, QVector<CK_OBJECT_HANDLE> &objects)
{
    objects.clear();
    if (!fns || !fns->C_FindObjectsInit || !fns->C_FindObjects || !fns->C_FindObjectsFinal
            || fns->C_FindObjectsInit(session, filter, count) != CKR_OK)
        return false;

    CK_OBJECT_HANDLE batch[32];
    CK_ULONG found = 0;
    CK_RV rv;
    // Короткая порция ещё не означает, что поиск исчерпан.
    while ((rv = fns->C_FindObjects(session, batch, 32, &found)) == CKR_OK && found > 0) {
        if (found > 32)
            break;
        for (CK_ULONG i = 0; i < found; ++i)
            objects.append(batch[i]);
    }
    const CK_RV end = fns->C_FindObjectsFinal(session);
    if (rv != CKR_OK || found != 0 || end != CKR_OK) {
        objects.clear();
        return false;
    }
    return true;
}

bool findByClass(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session,
                 CK_OBJECT_CLASS cls, QVector<CK_OBJECT_HANDLE> &objects, const QByteArray &id)
{
    CK_ATTRIBUTE filter[] = {
        {CKA_CLASS, &cls, sizeof(cls)},
        {CKA_ID, const_cast<char *>(id.constData()), static_cast<CK_ULONG>(id.size())}
    };
    return findObjects(fns, session, filter, id.isEmpty() ? 1 : 2, objects);
}

} // namespace pkcs11
