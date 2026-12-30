#include "pkcs11_objects.h"
#include "der.h"
#include "pkcs11_csr.h"
#include "pkcs11_query.h"
#include "tokensession.h"
#include "diagnostics.h"
#include "tokenwatcher.h"
#include "exportfile.h"
#include "cryptoprosession.h"
#include "cryptopro_capi_minimal.h"
#include <climits>
#include <cstdio>

#include <QtTest/QtTest>
#include <cstring>

namespace {

// Два сертификата и копия первого на одной паре. Сначала отдаём ключ,
// чтобы проверить, что сбой удаления сертификата сохраняет ключ.
using Handles = QVector<CK_OBJECT_HANDLE>;
enum Failure { None, Init, Fetch, Final, Class, Value, RemoveCert, RemoveKey, Empty, AfterDelete,
               SlotCount, SlotList, SlotInfo, TokenInfo, NoSlots };
Failure failAt;
Handles pending, removed;
int idCalls, finalCalls, loginCalls, sessionEnds;
CK_RV loginResult;
QByteArray deviceSerial;

QVariantMap device(int slot, const QString &serial, const QString &connection)
{
    return {{"slotId", slot}, {"serial", serial}, {"connection", connection}};
}

CK_FUNCTION_LIST_PREFIX fakeApi()
{
    CK_FUNCTION_LIST_PREFIX api = {};
    api.C_Initialize = [](void *) { return CKR_OK; };
    api.C_Finalize = [](void *) { ++sessionEnds; return CKR_OK; };
    api.C_GetSlotList = [](CK_BBOOL, CK_SLOT_ID *ids, CK_ULONG *count) -> CK_RV {
        if (failAt == (ids ? SlotList : SlotCount))
            return 5;
        if (ids) {
            if (*count < 2)
                return 5;
            ids[0] = 1;
            ids[1] = 2;
        }
        *count = failAt == NoSlots ? 0 : 2;
        return CKR_OK;
    };
    api.C_GetSlotInfo = [](CK_SLOT_ID slot, CK_SLOT_INFO *info) -> CK_RV {
        if (slot == 2 && failAt == SlotInfo)
            return 5;
        std::memcpy(info->slotDescription, slot == 1 ? "USB" : "NFC", 3);
        return CKR_OK;
    };
    api.C_OpenSession = [](CK_SLOT_ID slot, CK_FLAGS, void *, void *, CK_SESSION_HANDLE *s) {
        *s = slot;
        return CKR_OK;
    };
    api.C_CloseSession = api.C_Logout = [](CK_SESSION_HANDLE) { return CKR_OK; };
    api.C_Login = [](CK_SESSION_HANDLE, CK_USER_TYPE, CK_UTF8CHAR *, CK_ULONG) {
        ++loginCalls;
        return loginResult;
    };
    api.C_GetTokenInfo = [](CK_SLOT_ID slot, CK_TOKEN_INFO *info) -> CK_RV {
        if (slot == 2 && failAt == TokenInfo)
            return 5;
        std::memset(info->serialNumber, ' ', sizeof(info->serialNumber));
        std::memcpy(info->serialNumber, deviceSerial.constData(), deviceSerial.size());
        return CKR_OK;
    };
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
        if (failAt == Empty)
            pending.clear();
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
        return failAt == Final || (failAt == AfterDelete && !removed.isEmpty()) ? 5 : CKR_OK;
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

CK_RV listFunctions(CK_FUNCTION_LIST_PREFIX **out)
{
    *out = &api;
    return CKR_OK;
}

CK_RV signCmsStub(CK_SESSION_HANDLE, CK_BYTE *, CK_ULONG, CK_OBJECT_HANDLE, CK_BYTE **,
                  CK_ULONG *, CK_OBJECT_HANDLE, CK_OBJECT_HANDLE *, CK_ULONG, CK_ULONG)
{
    return CKR_FUNCTION_NOT_SUPPORTED;
}

CK_RV freeBufferStub(CK_BYTE *) { return CKR_OK; }

} // namespace

class Regressions : public QObject
{
    Q_OBJECT

private slots:
    void init()
    {
        removed.clear();
        deviceSerial = "A";
        sessionEnds = loginCalls = idCalls = finalCalls = 0;
        loginResult = CKR_OK;
        failAt = None;
    }

    void usbLoginFollowsDevice()
    {
        TokenSession session(nullptr, reinterpret_cast<QFunctionPointer>(listFunctions));
        const auto a = device(1, "A", "USB");
        const auto b = device(2, "B", "USB");
        session.syncWithTokens({a, b});
        session.openUsb(1, "A");
        QTRY_VERIFY(!session.busy());
        session.login(1, "test");
        QTRY_VERIFY(!session.busy());
        QVERIFY(session.loggedIn());
        session.clear();
        session.openUsb(1, "A");
        QVERIFY(!session.busy());
        QCOMPARE(session.objects().size(), 2);
        QVERIFY(session.objects().first().toMap().value("hasKey").toBool());
        QCOMPARE(loginCalls, 1);
        deviceSerial = "B";
        session.openUsb(2, "B");
        QTRY_VERIFY(!session.busy());
        QVERIFY(!session.loggedIn());
        session.login(2, "test");
        session.syncWithTokens({a});
        QTRY_VERIFY(!session.busy());
        QVERIFY(!session.loggedIn());
        QVERIFY(session.objects().isEmpty());
        QVERIFY(!session.objectsAvailable());
    }

    void refusedCachedLogin_data()
    {
        QTest::addColumn<bool>("cms");
        QTest::addColumn<CK_RV>("refusal");
        QTest::newRow("csr-incorrect") << false << CKR_PIN_INCORRECT;
        QTest::newRow("csr-locked") << false << CKR_PIN_LOCKED;
        QTest::newRow("cms-incorrect") << true << CKR_PIN_INCORRECT;
        QTest::newRow("cms-locked") << true << CKR_PIN_LOCKED;
    }

    void refusedCachedLogin()
    {
        QFETCH(bool, cms);
        QFETCH(CK_RV, refusal);
        TokenSession session(nullptr, reinterpret_cast<QFunctionPointer>(listFunctions),
                             reinterpret_cast<QFunctionPointer>(signCmsStub),
                             reinterpret_cast<QFunctionPointer>(freeBufferStub));
        session.syncWithTokens({device(1, "A", "USB")});
        session.openUsb(1, "A");
        QTRY_VERIFY(!session.busy());
        session.login(1, "test");
        QTRY_VERIFY(!session.busy());
        QVERIFY(session.loggedIn());
        const auto objects = session.objects();
        QCOMPARE(objects.size(), 2);

        const auto request = [&]() {
            if (cms)
                session.signCmsCached(1, "78", "QQ==", "", true, "", "");
            else
                session.createCsrCached(1, "78", "Тест", "", "", "RU", "", "", "");
        };
        // Вход успешен, но для CMS нет файла, для CSR нет функций подписи.
        request();
        QTRY_VERIFY(!session.busy());
        QCOMPARE(loginCalls, 2);
        QCOMPARE(session.outcome(), -1);
        QVERIFY(session.loggedIn());
        QVERIFY(session.objectsAvailable());
        QCOMPARE(session.objects(), objects);

        loginResult = refusal;
        request();
        QTRY_VERIFY(!session.busy());
        QCOMPARE(loginCalls, 3);
        QCOMPARE(session.outcome(), -1);
        QVERIFY(session.result().contains("PIN"));
        QVERIFY(!session.loggedIn());
        QVERIFY(!session.objectsAvailable());
        QVERIFY(session.objects().isEmpty());
        request();
        QVERIFY(!session.busy());
        QCOMPARE(loginCalls, 3);
        loginResult = CKR_OK;
        session.login(1, "new");
        QTRY_VERIFY(!session.busy());
        QVERIFY(session.loggedIn());
        QCOMPARE(loginCalls, 4);
    }

    void failedSearchAndEmptyDevice()
    {
        TokenSession session(nullptr, reinterpret_cast<QFunctionPointer>(listFunctions));
        session.syncWithTokens({device(1, "A", "USB")});
        failAt = Final;
        session.openUsb(1, "A");
        QTRY_VERIFY(!session.busy());
        QCOMPARE(session.outcome(), -1);
        QVERIFY(!session.objectsAvailable());
        session.login(1, "test");
        QTRY_VERIFY(!session.busy());
        QCOMPARE(session.outcome(), -1);
        QVERIFY(!session.loggedIn());
        QVERIFY(!session.objectsAvailable());
        QVERIFY(session.result().contains("список объектов"));
        failAt = Empty;
        session.login(1, "test");
        QTRY_VERIFY(!session.busy());
        QCOMPARE(session.outcome(), 1);
        QVERIFY(session.loggedIn());
        QVERIFY(session.objectsAvailable());
        QVERIFY(session.objects().isEmpty());
    }

    void failedRefreshAfterDelete()
    {
        TokenSession session(nullptr, reinterpret_cast<QFunctionPointer>(listFunctions));
        session.syncWithTokens({device(1, "A", "USB")});
        session.openUsb(1, "A");
        QTRY_VERIFY(!session.busy());
        session.login(1, "test");
        QTRY_VERIFY(!session.busy());
        failAt = AfterDelete;
        session.deleteObjectsCached(1, "78", "QQ==", false);
        QTRY_VERIFY(!session.busy());
        QCOMPARE(removed, (Handles{1, 4}));
        QCOMPARE(session.outcome(), 1);
        QVERIFY(session.result().contains("Удалено"));
        QVERIFY(session.result().contains("список объектов"));
        QVERIFY(!session.objectsAvailable());
        QVERIFY(!session.loggedIn());

        removed.clear();
        session.deleteCertPublic(1, "78", "QQ==");
        QTRY_VERIFY(!session.busy());
        QCOMPARE(removed, (Handles{1, 4}));
        QCOMPARE(session.outcome(), 1);
        QVERIFY(session.result().contains("список объектов"));
        QVERIFY(!session.objectsAvailable());

        // После ошибки чтения NFC сохраняет последний подтверждённый снимок.
        removed.clear();
        session.syncWithTokens({device(1, "A", "NFC")});
        const auto card = session.selectNfc(true);
        session.nfcRead(1, "test");
        QTRY_VERIFY(!session.busy());
        session.commitNfc(card, true);
        QCOMPARE(session.nfcObjects().size(), 2);
        session.deleteObjects(1, "test", "78", "QQ==", false);
        QTRY_VERIFY(!session.busy());
        QCOMPARE(removed, (Handles{1, 4}));
        QVERIFY(!session.objectsAvailable());
        session.updateNfcObjects();
        QCOMPARE(session.nfcObjects().size(), 2);
    }

    void rejectReplacedNfc()
    {
        TokenSession session(nullptr, reinterpret_cast<QFunctionPointer>(listFunctions));
        const auto a = device(1, "A", "NFC");
        session.syncWithTokens({a});
        QCOMPARE(session.selectNfc(true), a);
        session.commitNfc(a, false);
        session.syncWithTokens({device(1, "B", "NFC")});
        QVERIFY(session.selectNfc(false).isEmpty());
        QVERIFY(!session.nfcWarning().isEmpty());
        session.syncWithTokens({device(1, "", "NFC")});
        QVERIFY(session.selectNfc(false).isEmpty());
        const auto moved = device(9, "A", "NFC");
        session.syncWithTokens({device(1, "B", "NFC"), moved});
        QCOMPARE(session.selectNfc(false), moved);
        // Карта сменена между снимком и открытием сессии.
        deviceSerial = "B";
        session.deleteObjects(9, "test", "78", "QQ==", true);
        QTRY_VERIFY(!session.busy());
        QCOMPARE(session.outcome(), -1);
        QCOMPARE(loginCalls, 0);
        QVERIFY(removed.isEmpty());
    }

    void refreshOnceAfterCreate()
    {
        CryptoProSession session;
        session.setProviderTypes({80});
        session.setEnabled(true);
        session.createContainer("reader", "example", 80, "test");
        session.refresh(); // событие во время записи
        QTRY_COMPARE(session.createOutcome(), 1);
        QTRY_VERIFY(!session.busy());
        QCOMPARE(session.scanSerial(), 1);
        QTest::qWait(50);
        QCOMPARE(session.scanSerial(), 1);
        QVERIFY(!session.busy());
    }

    void lostWriteResponse()
    {
        CryptoProSession session;
        session.setProviderTypes({80});
        session.setEnabled(true);
        session.createContainer("reader", "missing-response", 80, "test");
        QTRY_COMPARE(session.createOutcome(), -2);
        QTRY_COMPARE(session.scanSerial(), 1);
        QVERIFY(session.createResult().contains("неизвестен"));
    }

    void exportPreservesExistingFiles()
    {
        TokenSession session(nullptr, reinterpret_cast<QFunctionPointer>(listFunctions));
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto dir = directory.path();
        QVERIFY(session.saveCsrToFile("one", dir, "same").startsWith("Сохранено"));
        QVERIFY(!session.saveCsrToFile("two", dir, "same.CSR").startsWith("Сохранено"));
        QFile csr(directory.filePath("same.csr"));
        QVERIFY(csr.open(QFile::ReadOnly));
        QCOMPARE(csr.readAll(), QByteArray("one"));
        QVERIFY(session.exportCertificate("QQ==", "der", dir, "cert").startsWith("Сохранено"));
        QVERIFY(!session.exportCertificate("Qg==", "der", dir, "cert").startsWith("Сохранено"));
        QFile der(directory.filePath("cert.der"));
        QVERIFY(der.open(QFile::ReadOnly));
        QCOMPARE(der.readAll(), QByteArray("A"));
        QVERIFY(!exportfile::saveRequest("data", der.fileName(), "name").first);
        QVERIFY(exportfile::saveRequest("data", dir, "folder/test").first);
        QVERIFY(QFileInfo::exists(directory.filePath("foldertest.csr")));
        QCOMPARE(QDir(dir).entryList(QDir::Hidden | QDir::Files).size(), 3);
    }

    void closingWaitsForSession()
    {
        {
            TokenSession session(nullptr, reinterpret_cast<QFunctionPointer>(listFunctions));
            session.syncWithTokens({device(1, "A", "USB")});
            session.openUsb(1, "A");
            QVERIFY(session.busy());
        }
        QCOMPARE(sessionEnds, 1);
    }

    void diagnosticsUsesLatestVersion()
    {
        Diagnostics diagnostics;
        diagnostics.setCryptoProEnabled(true);
        diagnostics.setCryptoProVersion("old");
        diagnostics.setCryptoProVersion("new");
        int versions = 0;
        for (const auto &row : diagnostics.rows()) {
            if (row.toMap().value("id") == "cryptoprover") {
                ++versions;
                QCOMPARE(row.toMap().value("detail").toString(), QString("new"));
            }
        }
        QCOMPARE(versions, 1);
        diagnostics.setCryptoProEnabled(false);
        QVERIFY(diagnostics.rows().isEmpty());
    }

    void slotEnumerationError_data()
    {
        QTest::addColumn<int>("failure");
        QTest::newRow("count") << int(SlotCount);
        QTest::newRow("list") << int(SlotList);
        QTest::newRow("reader") << int(SlotInfo);
        QTest::newRow("device") << int(TokenInfo);
    }

    void slotEnumerationError()
    {
        QFETCH(int, failure);
        const auto getList = reinterpret_cast<QFunctionPointer>(listFunctions);
        TokenWatcher watcher(nullptr, getList);
        TokenSession session(nullptr, getList);
        connect(&watcher, &TokenWatcher::tokensChanged, &session, [&]() {
            session.syncWithTokens(watcher.tokens(), watcher.snapshotValid());
        });
        int snapshots = 0;
        connect(&watcher, &TokenWatcher::snapshotReady, &session, [&]() {
            ++snapshots;
        }, Qt::QueuedConnection);
        watcher.start();
        QTRY_COMPARE(snapshots, 1);
        const auto devices = watcher.tokens();
        QCOMPARE(devices.size(), 2);
        session.openUsb(1, "A");
        QTRY_VERIFY(!session.busy());
        session.login(1, "test");
        QTRY_VERIFY(!session.busy());
        QVERIFY(session.loggedIn());
        QVERIFY(session.usbReaderSelected("USB"));
        const auto objects = session.objects();
        QCOMPARE(objects.size(), 2);

        failAt = Failure(failure);
        watcher.refresh();
        QTRY_COMPARE(snapshots, 2);
        QVERIFY(!watcher.snapshotValid());
        QVERIFY(watcher.status().contains("C_Get"));
        QCOMPARE(watcher.tokens(), devices);
        QVERIFY(session.loggedIn());
        QCOMPARE(session.objects(), objects);
        QVERIFY(!session.usbReaderSelected("USB"));
        session.deleteObjectsCached(1, "78", "QQ==", true);
        QVERIFY(!session.busy());
        QCOMPARE(session.outcome(), -1);
        QCOMPARE(loginCalls, 1);
        QVERIFY(removed.isEmpty());
        session.deleteCertPublic(1, "78", "QQ==");
        QVERIFY(!session.busy());
        QVERIFY(removed.isEmpty());
        session.login(1, "test");
        QVERIFY(!session.busy());
        session.refreshUsbObjects();
        QVERIFY(!session.busy());
        QCOMPARE(loginCalls, 1);

        failAt = None;
        watcher.refresh();
        QTRY_COMPARE(snapshots, 3);
        QVERIFY(watcher.snapshotValid());
        QVERIFY(session.loggedIn());
        QVERIFY(session.usbReaderSelected("USB"));
        QCOMPARE(session.objects(), objects);
        QCOMPARE(loginCalls, 1);
        failAt = Failure(failure);
        watcher.refresh();
        QTRY_COMPARE(snapshots, 4);
        QVERIFY(session.selectNfc(true).isEmpty());
        QVERIFY(!session.nfcWarning().isEmpty());
        session.openUsb(1, "A");
        QVERIFY(!session.busy());
        deviceSerial = "B";
        failAt = None;
        watcher.refresh();
        QTRY_COMPARE(snapshots, 5);
        QVERIFY(!session.loggedIn());
        QVERIFY(session.objects().isEmpty());
        QCOMPARE(loginCalls, 1);

        session.openUsb(1, "B");
        QTRY_VERIFY(!session.busy());
        session.login(1, "new");
        QTRY_VERIFY(!session.busy());
        QVERIFY(session.loggedIn());
        failAt = NoSlots;
        watcher.refresh();
        QTRY_COMPARE(snapshots, 6);
        QVERIFY(watcher.snapshotValid());
        QVERIFY(watcher.tokens().isEmpty());
        QVERIFY(!session.loggedIn());
        QVERIFY(session.objects().isEmpty());
    }

    void restartMonitorAfterTransientFailure()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto path = directory.filePath("attempts");
        qputenv("MOCK_MONITOR_LOG", path.toUtf8());
        TokenWatcher watcher(nullptr, reinterpret_cast<QFunctionPointer>(listFunctions));
        watcher.start();
        QTRY_COMPARE(QFileInfo(path).size(), qint64(2));
        QTRY_VERIFY(watcher.status().contains("C_WaitForSlotEvent"));
        watcher.refresh();
        QTest::qWait(100);
        QCOMPARE(QFileInfo(path).size(), qint64(2));
        qunsetenv("MOCK_MONITOR_LOG");
    }

    void csrFieldsBeforeLogin()
    {
        TokenSession session(nullptr, reinterpret_cast<QFunctionPointer>(listFunctions));
        session.syncWithTokens({device(1, "A", "NFC")});
        QVERIFY(!session.selectNfc(true).isEmpty());
        QVERIFY(session.csrFieldError("", "").isEmpty());
        QVERIFY(session.csrFieldError("ru", "user+mail@example.org").isEmpty());
        for (const QString &country : QStringList{"R", "RUS", "1A", "РФ", "ÜS"})
            QVERIFY(!session.csrFieldError(country, "").isEmpty());

        session.createCsr(1, "test", "78", "Тест", "", "", "R", "", "", "");
        QCOMPARE(session.outcome(), -1);
        QCOMPARE(session.result(), session.csrFieldError("R", ""));
        for (const QString &email : QStringList{"имя@example.org", "é@example.org", "a\nb"}) {
            session.createCsr(1, "test", "78", "Тест", "", "", "RU", "", "", email);
            QCOMPARE(session.outcome(), -1);
            QVERIFY(!session.busy());
            QVERIFY(!session.result().isEmpty());
            pkcs11::CsrDn dn;
            dn.email = email;
            const auto result = pkcs11::createCsr(&api, 1, "x", dn);
            QVERIFY(!result.ok);
            QCOMPARE(result.message, session.result());
        }
        QCOMPARE(loginCalls, 0);
        QCOMPARE(sessionEnds, 0);
    }

    void derBounds()
    {
        const auto shortItem = asn1::readTlv(QByteArray::fromHex("040141"), 0);
        QVERIFY(shortItem.is(0x04));
        QCOMPARE(shortItem.len, 1);
        const QByteArray data = QByteArray::fromHex("30820100") + QByteArray(256, 'x');
        const auto item = asn1::readTlv(data, 0);
        QVERIFY(item.is(0x30));
        QCOMPARE(item.len, 256);
        QCOMPARE(item.end(), data.size());
        QVERIFY(!asn1::readTlv(data, 0, data.size() - 1).ok);
        QVERIFY(!asn1::readTlv(data, INT_MAX).ok);
        QVERIFY(!asn1::readTlv(data, -1).ok);
        for (const char *bytes : {"", "30", "3080", "308201", "30857fffffffff",
                                  "30847fffffff", "308480000000", "3084ffffffff"})
            QVERIFY2(!asn1::readTlv(QByteArray::fromHex(bytes), 0).ok, bytes);
    }

    void certificateKeyBounds()
    {
        // Минимальная структура полей для извлечения ключа с обёрткой OCTET STRING.
        const QByteArray cert = QByteArray::fromHex(
                    "3017 3015 020101 3000 3000 3000 3000 3008 3000 0304 00 040141");
        QCOMPARE(asn1::publicKeyFromCertificate(cert), QByteArray("A"));
        // Последний байт есть в буфере, но выходит за пределы одного из родителей.
        for (int offset : {1, 3, 16}) {
            QByteArray truncated = cert;
            truncated[offset] = char(cert.at(offset) - 1);
            QVERIFY(asn1::publicKeyFromCertificate(truncated).isEmpty());
        }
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

    void keysWithoutCertificates()
    {
        auto fns = fakeApi();
        fns.C_FindObjectsInit = [](CK_SESSION_HANDLE, CK_ATTRIBUTE *attrs, CK_ULONG n) -> CK_RV {
            if (n != 1 || attrs[0].type != CKA_CLASS)
                return 5;
            const auto cls = *static_cast<CK_OBJECT_CLASS *>(attrs[0].pValue);
            pending.clear();
            if (cls == CKO_PRIVATE_KEY)
                pending = {1, 2};
            if (cls == CKO_PUBLIC_KEY)
                pending = {3, 4};
            return CKR_OK;
        };
        fns.C_GetAttributeValue = [](CK_SESSION_HANDLE, CK_OBJECT_HANDLE h, CK_ATTRIBUTE *a,
                                     CK_ULONG) -> CK_RV {
            if (a->type != CKA_ID || (a->pValue && a->ulValueLen < 1))
                return 5;
            // 1 и 3 образуют пару. 2 и 4 имеют разные идентификаторы.
            if (a->pValue)
                *static_cast<char *>(a->pValue) = h == 3 ? 1 : h;
            a->ulValueLen = 1;
            return CKR_OK;
        };
        QVariantList rows;
        QVERIFY(pkcs11::listTokenObjects(&fns, 1, true, rows));
        QCOMPARE(rows.size(), 3);
        QMap<QString, QString> classes;
        for (const QVariant &value : rows) {
            const auto row = value.toMap();
            classes.insert(row.value("idHex").toString(), row.value("keyClass").toString());
        }
        QCOMPARE(classes.value("01"), QStringLiteral("ключевая пара"));
        QCOMPARE(classes.value("02"), QStringLiteral("только закрытый ключ"));
        QCOMPARE(classes.value("04"), QStringLiteral("только открытый ключ"));
    }

    void containerModes()
    {
        // Перечисляем пары имён CapiLite. Только режим PKCS#11 даёт CKA_ID
        // из имени и не требует открытия контейнера для чтения сертификата.
        static QList<QByteArray> opened;
        opened.clear();
        capi::Api provider;
        provider.enumProviders = [](capi::Dword index, capi::Dword *, capi::Dword,
                                    capi::Dword *type, char *name, capi::Dword *size) -> capi::Bool {
            if (index != 0 || (name && *size < sizeof("test")))
                return false;
            *type = capi::ProvGost2012_256;
            *size = sizeof("test");
            if (name)
                std::memcpy(name, "test", *size);
            return true;
        };
        provider.acquireContext = [](capi::CryptProv *p, const char *name, const char *,
                                     capi::Dword, capi::Dword) -> capi::Bool {
            *p = 1;
            if (name)
                opened.append(name);
            return true;
        };
        provider.releaseContext = [](capi::CryptProv, capi::Dword) { return 1; };
        provider.getProvParam = [](capi::CryptProv, capi::Dword param, capi::Byte *out,
                                   capi::Dword *size, capi::Dword flags) -> capi::Bool {
            if (param != capi::PpEnumContainers)
                return false;
            static const QList<QByteArray> names = {
                QByteArrayLiteral("PKCS11_Rutoken\0reader/ID_A0"),
                QByteArrayLiteral("rutoken_fkc\0reader/ID_B0"),
                QByteArrayLiteral("rutoken_ecp\0reader/ID_C0"),
                QByteArrayLiteral("\0NFC/pkcs11/ID_D0")
            };
            static int next;
            if (flags & capi::CryptFirst)
                next = 0;
            if (next >= names.size())
                return false;
            const auto &entry = names.at(next++);
            if (*size < capi::Dword(entry.size()))
                return false;
            *size = entry.size();
            std::memcpy(out, entry.constData(), *size);
            return true;
        };
        provider.openSystemStore = [](capi::CryptProv, const char *) -> capi::CertStore { return nullptr; };
        provider.getUserKey = [](capi::CryptProv, capi::Dword, capi::CryptKey *) { return 0; };
        provider.getKeyParam = [](capi::CryptKey, capi::Dword, capi::Byte *, capi::Dword *,
                                  capi::Dword) { return 0; };
        provider.destroyKey = [](capi::CryptKey) { return 1; };

        const auto result = capi::scan(provider, QString(), {capi::ProvGost2012_256});
        const auto rows = result.value("containers").toList();
        QCOMPARE(rows.size(), 4);
        QStringList ids, modes;
        for (const auto &row : rows) {
            const auto container = row.toMap();
            modes.append(container.value("mediaMode").toString());
            ids.append(container.value("keyIdHex").toString());
        }
        QVERIFY(!modes.contains(QString()));
        QCOMPARE(modes.at(0), modes.at(3));
        modes.removeDuplicates();
        QCOMPARE(modes.size(), 3);
        QCOMPARE(ids, (QStringList{"a0", "", "", "d0"}));
        QCOMPARE(opened, (QList<QByteArray>{"reader/ID_B0", "reader/ID_C0"}));
    }

    void groupCopiesAndReuseId()
    {
        QVariantList rows;
        QVERIFY(pkcs11::listTokenObjects(&api, 1, true, rows));
        QCOMPARE(rows.size(), 2);
        for (const auto &row : rows)
            QVERIFY(row.toMap().value("hasKey").toBool());
        QCOMPARE(idCalls, 8);
    }
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // В дочерних процессах нет обращения к библиотекам или устройству.
    if (app.arguments().value(1) == "--pkcs11-slot-event-helper") {
        if (qgetenv("MOCK_MONITOR_LOG").isEmpty())
            return app.exec(); // ожидание событий до остановки TokenWatcher
        QFile log(QString::fromUtf8(qgetenv("MOCK_MONITOR_LOG")));
        if (!log.open(QFile::Append) || log.write("x") != 1 || !log.flush())
            return 1;
        return log.size() == 1 ? 8 : 7; // временная ошибка, затем функция не поддерживается
    }
    if (app.arguments().value(1) == "--cryptopro-write-helper") {
        QFile input;
        if (!input.open(stdin, QIODevice::ReadOnly))
            return 1;
        if (!input.readAll().contains("missing-response"))
            std::puts("RUTOKEN_CRYPTOPRO_JSON:{\"ok\":true,\"message\":\"created\"}");
        return 0;
    }
    if (app.arguments().value(1) == "--cryptopro-scan-helper") {
        std::puts("RUTOKEN_CRYPTOPRO_JSON:{\"available\":true}");
        return 0;
    }
    Regressions tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "regressions.moc"
