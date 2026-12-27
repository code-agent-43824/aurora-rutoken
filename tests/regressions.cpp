#include "pkcs11_objects.h"
#include "pkcs11_query.h"

#include <QtTest/QtTest>
#include <cstring>

namespace {

// Два сертификата и копия первого на одной паре. Сначала отдаём ключ,
// чтобы проверить, что сбой удаления сертификата сохраняет ключ.
using Handles = QVector<CK_OBJECT_HANDLE>;
enum Failure { None, Init, Fetch, Final, Class, Value, RemoveCert, RemoveKey };
Failure failAt;
Handles pending, removed;
int idCalls, finalCalls;

CK_FUNCTION_LIST_PREFIX fakeApi()
{
    CK_FUNCTION_LIST_PREFIX api = {};
    api.C_FindObjectsInit = [](CK_SESSION_HANDLE, CK_ATTRIBUTE *attrs, CK_ULONG n) -> CK_RV {
        if (failAt == Init)
            return 5;
        pending = Handles{3, 1, 2, 4};
        for (CK_ULONG i = 0; i < n; ++i) {
            if (attrs[i].type == CKA_ID) {
                if (QByteArray(static_cast<char *>(attrs[i].pValue), attrs[i].ulValueLen) != "x")
                    pending.clear();
            } else if (attrs[i].type == CKA_CLASS) {
                const auto cls = *static_cast<CK_OBJECT_CLASS *>(attrs[i].pValue);
                if (cls == CKO_CERTIFICATE)
                    pending = Handles{1, 2, 4};
                else if (cls == CKO_PRIVATE_KEY)
                    pending = Handles{3};
                else
                    pending.clear();
            }
        }
        return CKR_OK;
    };
    api.C_FindObjects = [](CK_SESSION_HANDLE, CK_OBJECT_HANDLE *out, CK_ULONG, CK_ULONG *n) -> CK_RV {
        if (failAt == Fetch && pending.size() == 2)
            return 5;
        *n = pending.isEmpty() ? 0 : 1;
        if (*n)
            *out = pending.takeFirst();
        return CKR_OK;
    };
    api.C_FindObjectsFinal = [](CK_SESSION_HANDLE) -> CK_RV {
        ++finalCalls;
        return failAt == Final ? 5 : CKR_OK;
    };
    api.C_GetAttributeValue = [](CK_SESSION_HANDLE, CK_OBJECT_HANDLE h, CK_ATTRIBUTE *a,
                                 CK_ULONG) -> CK_RV {
        QByteArray bytes;
        if (a->type == CKA_CLASS) {
            if (failAt == Class && h == 2)
                return 5;
            const CK_OBJECT_CLASS cls = h == 3 ? CKO_PRIVATE_KEY : CKO_CERTIFICATE;
            bytes = QByteArray(reinterpret_cast<const char *>(&cls), sizeof(cls));
        } else if (a->type == CKA_ID) {
            ++idCalls;
            bytes = "x";
        } else if (a->type == CKA_VALUE) {
            if (failAt == Value && h == 2)
                return 5;
            bytes = h == 2 ? "B" : "A";
        } else {
            return 5;
        }
        if (a->pValue) {
            if (a->ulValueLen < static_cast<CK_ULONG>(bytes.size()))
                return 5;
            std::memcpy(a->pValue, bytes.constData(), bytes.size());
        }
        a->ulValueLen = bytes.size();
        return CKR_OK;
    };
    api.C_DestroyObject = [](CK_SESSION_HANDLE, CK_OBJECT_HANDLE h) -> CK_RV {
        removed.append(h);
        return (failAt == RemoveCert && h == 1) || (failAt == RemoveKey && h == 3)
                ? 5 : CKR_OK;
    };
    return api;
}

CK_FUNCTION_LIST_PREFIX api = fakeApi();

} // namespace

class Regressions : public QObject
{
    Q_OBJECT

private slots:
    void init()
    {
        removed.clear();
        idCalls = finalCalls = 0;
        failAt = None;
    }

    void selectObjects()
    {
        QVERIFY(pkcs11::destroyObjects(&api, 1, "x", "A", true).first);
        QCOMPARE(removed, (Handles{1, 4, 3}));
        removed.clear();
        QVERIFY(pkcs11::destroyObjects(&api, 1, "x", "A", false).first);
        QCOMPARE(removed, (Handles{1, 4}));
        removed.clear();
        QVERIFY(pkcs11::destroyObjects(&api, 1, "x", "", true).first);
        QCOMPARE(removed, Handles{3});
    }

    void failBeforeDeletion()
    {
        for (Failure error : {Init, Fetch, Final, Class, Value, None}) {
            failAt = error;
            finalCalls = 0;
            const QByteArray der = error == None ? "missing" : "A";
            QVERIFY(!pkcs11::destroyObjects(&api, 1, "x", der, true).first);
            QVERIFY(removed.isEmpty());
            QCOMPARE(finalCalls, error == Init ? 0 : 1);
        }
        QVERIFY(!pkcs11::destroyObjects(&api, 1, "", "A", true).first);
        QVERIFY(!pkcs11::destroyObjects(&api, 1, "x", "", false).first);
        QVERIFY(removed.isEmpty());
    }

    void partialDeletion()
    {
        failAt = RemoveCert;
        QVERIFY(!pkcs11::destroyObjects(&api, 1, "x", "A", true).first);
        QCOMPARE(removed, Handles{1});
        failAt = RemoveKey;
        const auto result = pkcs11::destroyObjects(&api, 1, "x", "A", true);
        QVERIFY(!result.first);
        QVERIFY(result.second.contains("2 из 3"));
    }

    void groupCopiesAndReuseId()
    {
        const auto rows = pkcs11::listTokenObjects(&api, 1, true);
        QCOMPARE(rows.size(), 2);
        for (const auto &row : rows)
            QVERIFY(row.toMap().value("hasKey").toBool());
        QCOMPARE(idCalls, 8);
    }
};

QTEST_GUILESS_MAIN(Regressions)
#include "regressions.moc"
