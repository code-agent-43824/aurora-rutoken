#include "tokensession.h"
#include "pkcs11_certimport.h"
#include "pkcs11_cms.h"
#include "pkcs11_guard.h"
#include "pkcs11_csr.h"
#include "pkcs11_errors.h"
#include "pkcs11_keygen.h"
#include "pkcs11_minimal.h"
#include "pkcs11_objects.h"
#include "pkcs11_tokens.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QMutex>
#include <QtCore/QPair>
#include <QtCore/QStandardPaths>
#include <QtCore/QStringList>

#include <cstring>
#include <functional>

namespace {
const QString kLibraryPath = QStringLiteral(
    "/usr/lib/3rdparty/ru.rutoken.librtpkcs11ecp/librtpkcs11ecp.so");
// Действенная подсказка: библиотека Рутокен ставится отдельным официальным
// пакетом (см. README, канал доставки — два RPM рядом).
const QString kLibraryMissing = QStringLiteral(
    "Библиотека PKCS#11 Рутокен не загружена — установите официальный пакет "
    "ru.rutoken.librtpkcs11ecp");

// Человекочитаемое состояние PIN пользователя по флагам токена (fallback, если
// vendor-функция недоступна).
QString pinAttemptsHint(CK_FLAGS flags)
{
    if (flags & CKF_USER_PIN_LOCKED)
        return QStringLiteral("PIN-код заблокирован");
    if (flags & CKF_USER_PIN_FINAL_TRY)
        return QStringLiteral("последняя попытка");
    if (flags & CKF_USER_PIN_COUNT_LOW)
        return QStringLiteral("осталось мало попыток");
    return QString();
}

// Vendor-функции Рутокена (dlsym-указатели передаём как QFunctionPointer).
typedef CK_RV (*ExGetTokenInfoExtendedFn)(CK_SLOT_ID, void *);
typedef CK_RV (*ExSetTokenNameFn)(CK_SESSION_HANDLE, CK_UTF8CHAR *, CK_ULONG);
typedef CK_RV (*ExUnblockUserPINFn)(CK_SESSION_HANDLE);

// Честный остаток попыток PIN пользователя через C_EX_GetTokenInfoExtended.
// Размер CK_TOKEN_INFO_EXTENDED различается по архитектурам, поэтому подбираем
// принятый размер probe'ом (верный размер → CKR_OK), а поля читаем по
// фиксированным смещениям CK_ULONG: индекс 12 — max, 13 — осталось.
bool exUserPinRetries(ExGetTokenInfoExtendedFn fn, CK_SLOT_ID slot, CK_ULONG &left, CK_ULONG &maxCount)
{
    if (!fn)
        return false;
    unsigned char buf[320];
    for (CK_ULONG sz = 14 * sizeof(CK_ULONG); sz <= 256; sz += sizeof(CK_ULONG)) {
        std::memset(buf, 0, sizeof(buf));
        *reinterpret_cast<CK_ULONG *>(buf) = sz;
        if (fn(slot, buf) == CKR_OK) {
            maxCount = *reinterpret_cast<CK_ULONG *>(buf + 12 * sizeof(CK_ULONG));
            left = *reinterpret_cast<CK_ULONG *>(buf + 13 * sizeof(CK_ULONG));
            return true;
        }
    }
    return false;
}

// Сообщение об ошибке C_Login с честным остатком попыток (vendor), либо, если
// vendor-функция недоступна, качественным индикатором по флагам токена.
QString loginErrorMessage(CK_FUNCTION_LIST_PREFIX *fns, CK_SLOT_ID slotId, CK_RV rv,
                          ExGetTokenInfoExtendedFn exFn)
{
    QString hint;
    CK_ULONG left = 0, maxCount = 0;
    if (exUserPinRetries(exFn, slotId, left, maxCount)) {
        hint = maxCount > 0 ? QStringLiteral("осталось попыток: %1 из %2").arg(left).arg(maxCount)
                            : QStringLiteral("осталось попыток: %1").arg(left);
    } else if (fns->C_GetTokenInfo) {
        CK_TOKEN_INFO info;
        std::memset(&info, 0, sizeof(info));
        if (fns->C_GetTokenInfo(slotId, &info) == CKR_OK)
            hint = pinAttemptsHint(info.flags);
    }
    QString message;
    if (rv == CKR_PIN_INCORRECT)
        message = QStringLiteral("Неверный PIN-код");
    else if (rv == CKR_PIN_LOCKED)
        message = QStringLiteral("PIN-код заблокирован");
    else
        message = QStringLiteral("Ошибка входа: ") + pkcs11::rvMessage(rv);
    if (!hint.isEmpty())
        message += QStringLiteral(" (") + hint + QLatin1Char(')');
    return message;
}

// Проверяем серийный номер в том же цикле PKCS#11. Номер слота может
// остаться прежним после замены устройства.
QString openSelectedSession(CK_FUNCTION_LIST_PREFIX *fns, CK_SLOT_ID slotId,
                            const QString &serial, CK_FLAGS flags, CK_SESSION_HANDLE &session)
{
    const CK_RV rv = fns->C_OpenSession(slotId, flags, nullptr, nullptr, &session);
    if (rv != CKR_OK)
        return QStringLiteral("Не удалось открыть сессию: ") + pkcs11::rvMessage(rv);
    if (!pkcs11::matchesSerial(fns, slotId, serial)) {
        fns->C_CloseSession(session);
        return QStringLiteral("Не удалось подтвердить выбранное устройство. Подключите его заново");
    }
    return QString();
}

// Результат операции записи на токен для доставки в UI-поток.
struct WriteOutcome {
    int outcome = -1;
    QString message;
    QVariantList objects;
    bool refreshed = false;
};

// Общий цикл записи на токен под общим мьютексом PKCS#11:
// C_Initialize → C_OpenSession(R/W) → C_Login(USER) → op → перечитывание
// объектов → C_Logout → C_CloseSession → C_Finalize. Операцию (генерация ключа,
// импорт сертификата) выполняет op в залогиненной сессии и возвращает (ok, msg).
// pinBytes обнуляется сразу после C_Login. Список объектов перечитывается всегда
// (и при неуспехе op — показать текущее состояние токена).
WriteOutcome runTokenWrite(QFunctionPointer getFunctionList, qulonglong slotId,
                           const QString &serial, QByteArray pinBytes,
                           QFunctionPointer exGetTokenInfoExtended,
                           const std::function<QPair<bool, QString>(CK_FUNCTION_LIST_PREFIX *, CK_SESSION_HANDLE)> &op)
{
    WriteOutcome wo;

    typedef CK_RV (*GetListFn)(CK_FUNCTION_LIST_PREFIX **);
    GetListFn getList = reinterpret_cast<GetListFn>(getFunctionList);
    CK_FUNCTION_LIST_PREFIX *fns = nullptr;

    QMutexLocker locker(&pkcs11::globalMutex());

    const bool haveFns = getList(&fns) == CKR_OK && fns && fns->C_Initialize
            && fns->C_Finalize && fns->C_OpenSession && fns->C_CloseSession
            && fns->C_Login && fns->C_Logout;
    if (!haveFns) {
        pinBytes.fill('\0');
        wo.message = QStringLiteral("Библиотека не предоставляет функции сессии");
        return wo;
    }

    const CK_RV initRv = fns->C_Initialize(nullptr);
    const bool owns = (initRv == CKR_OK);
    if (!owns && initRv != CKR_CRYPTOKI_ALREADY_INITIALIZED) {
        pinBytes.fill('\0');
        wo.message = QStringLiteral("C_Initialize: ") + pkcs11::rvMessage(initRv);
        return wo;
    }

    // Запись объектов на токен требует R/W-сессии.
    CK_SESSION_HANDLE session = 0;
    const QString openError = openSelectedSession(fns, slotId, serial,
                                                  CKF_SERIAL_SESSION | CKF_RW_SESSION, session);
    if (!openError.isEmpty()) {
        if (owns)
            fns->C_Finalize(nullptr);
        pinBytes.fill('\0');
        wo.message = openError;
        return wo;
    }

    const CK_RV rv = fns->C_Login(session, CKU_USER,
                      reinterpret_cast<CK_UTF8CHAR *>(pinBytes.data()),
                      static_cast<CK_ULONG>(pinBytes.size()));
    pinBytes.fill('\0');
    const bool loggedIn = (rv == CKR_OK || rv == CKR_USER_ALREADY_LOGGED_IN);
    if (!loggedIn) {
        wo.message = loginErrorMessage(fns, static_cast<CK_SLOT_ID>(slotId), rv,
                                       reinterpret_cast<ExGetTokenInfoExtendedFn>(exGetTokenInfoExtended));
        fns->C_CloseSession(session);
        if (owns)
            fns->C_Finalize(nullptr);
        return wo;
    }

    const QPair<bool, QString> r = op(fns, session);
    wo.outcome = r.first ? 1 : -1;
    wo.message = r.second;

    // Перечитываем объекты в той же залогиненной сессии — результат сразу виден.
    wo.objects = pkcs11::listTokenObjects(fns, session, /*loggedIn*/ true);
    wo.refreshed = true;

    fns->C_Logout(session);
    fns->C_CloseSession(session);
    if (owns)
        fns->C_Finalize(nullptr);
    return wo;
}

// Понятное сообщение по коду PIN-операции (смена/разблокировка).
QString pinRvMessage(CK_RV rv)
{
    switch (rv) {
    case CKR_PIN_INCORRECT: return QStringLiteral("Неверный текущий PIN-код");
    case CKR_PIN_LOCKED: return QStringLiteral("PIN-код заблокирован");
    case CKR_PIN_INVALID: return QStringLiteral("Недопустимый PIN-код");
    case CKR_PIN_LEN_RANGE: return QStringLiteral("Недопустимая длина нового PIN-кода");
    default: return QStringLiteral("Ошибка: ") + pkcs11::rvMessage(rv);
    }
}

// Изолированный цикл операции в R/W-сессии БЕЗ входа/чтения объектов
// (для управления PIN): C_Initialize → C_OpenSession(R/W) → op → C_CloseSession
// → C_Finalize под общим мьютексом. Вход/смену PIN делает op и возвращает (ok, msg).
QPair<int, QString> runSessionOp(QFunctionPointer getFunctionList, qulonglong slotId,
                                 const QString &serial,
                                 const std::function<QPair<bool, QString>(CK_FUNCTION_LIST_PREFIX *, CK_SESSION_HANDLE)> &op)
{
    typedef CK_RV (*GetListFn)(CK_FUNCTION_LIST_PREFIX **);
    GetListFn getList = reinterpret_cast<GetListFn>(getFunctionList);
    CK_FUNCTION_LIST_PREFIX *fns = nullptr;

    QMutexLocker locker(&pkcs11::globalMutex());

    const bool haveFns = getList(&fns) == CKR_OK && fns && fns->C_Initialize
            && fns->C_Finalize && fns->C_OpenSession && fns->C_CloseSession;
    if (!haveFns)
        return qMakePair(-1, QStringLiteral("Библиотека не предоставляет функции сессии"));

    const CK_RV initRv = fns->C_Initialize(nullptr);
    const bool owns = (initRv == CKR_OK);
    if (!owns && initRv != CKR_CRYPTOKI_ALREADY_INITIALIZED)
        return qMakePair(-1, QStringLiteral("C_Initialize: ") + pkcs11::rvMessage(initRv));

    CK_SESSION_HANDLE session = 0;
    const QString openError = openSelectedSession(fns, slotId, serial,
                                                  CKF_SERIAL_SESSION | CKF_RW_SESSION, session);
    if (!openError.isEmpty()) {
        if (owns)
            fns->C_Finalize(nullptr);
        return qMakePair(-1, openError);
    }

    const QPair<bool, QString> r = op(fns, session);

    fns->C_CloseSession(session);
    if (owns)
        fns->C_Finalize(nullptr);
    return qMakePair(r.first ? 1 : -1, r.second);
}
} // namespace

TokenSession::TokenSession(QObject *parent, QFunctionPointer getFunctionList)
    : QObject(parent), m_getFunctionList(getFunctionList)
{
    connect(this, &TokenSession::finished, this, &TokenSession::onFinished);
    connect(this, &TokenSession::csrFinished, this, &TokenSession::onCsrFinished);
}

TokenSession::TokenSession(QObject *parent)
    : TokenSession(parent, nullptr)
{
    m_library.setFileName(kLibraryPath);
    if (m_library.load()) {
        m_getFunctionList = m_library.resolve("C_GetFunctionList");
        // Vendor-функции Рутокена экспортируются напрямую; их отсутствие не критично.
        m_exGetTokenInfoExtended = m_library.resolve("C_EX_GetTokenInfoExtended");
        m_exSetTokenName = m_library.resolve("C_EX_SetTokenName");
        m_exUnblockUserPin = m_library.resolve("C_EX_UnblockUserPIN");
        m_exPkcs7Sign = m_library.resolve("C_EX_PKCS7Sign");
        m_exFreeBuffer = m_library.resolve("C_EX_FreeBuffer");
    }
}

QString TokenSession::expectedSerial(qulonglong slot) const
{
    return m_targetSlot == slot ? m_targetSerial : QString();
}

bool TokenSession::usbPresent(qulonglong slot, const QString &serial) const
{
    for (const QVariant &value : m_tokens) {
        const QVariantMap token = value.toMap();
        if (token.value(QStringLiteral("connection")).toString() != QStringLiteral("NFC")
                && token.value(QStringLiteral("slotId")).toULongLong() == slot
                && !serial.isEmpty() && token.value(QStringLiteral("serial")).toString() == serial)
            return true;
    }
    return false;
}

void TokenSession::openUsb(qulonglong slotId, const QString &serial)
{
    if (m_busy)
        return;
    m_targetSlot = slotId;
    m_targetSerial = serial;
    m_targetNfc = false;
    if (m_loggedIn && m_cachedSlot == slotId && m_cachedSerial == serial
            && usbPresent(slotId, serial)) {
        m_objects = m_usbObjects;
        m_result.clear();
        m_outcome = 0;
        emit changed();
        return;
    }
    forgetLogin();
    clear();
    preview(slotId);
}

bool TokenSession::usbReaderSelected(const QString &reader) const
{
    if (m_targetNfc || reader.isEmpty() || m_targetSerial.isEmpty())
        return false;
    for (const QVariant &value : m_tokens) {
        const QVariantMap token = value.toMap();
        if (token.value(QStringLiteral("slotId")).toULongLong() == m_targetSlot
                && token.value(QStringLiteral("serial")).toString() == m_targetSerial
                && token.value(QStringLiteral("slotName")).toString() == reader)
            return true;
    }
    return false;
}

void TokenSession::refreshUsbObjects()
{
    if (!m_busy && !m_targetNfc && m_loggedIn && m_cachedSerial == m_targetSerial
            && m_cachedSlot == m_targetSlot)
        login(m_targetSlot, QString::fromUtf8(m_cachedPin.constData(), m_cachedPin.size()));
}

QVariantMap TokenSession::selectNfc(bool initial)
{
    if (m_busy)
        return QVariantMap();
    const QString expected = m_nfcToken.value(QStringLiteral("serial")).toString();
    QVariantMap selected;
    QString warning;
    for (const QVariant &value : m_tokens) {
        const QVariantMap token = value.toMap();
        if (token.value(QStringLiteral("connection")).toString() != QStringLiteral("NFC"))
            continue;
        const QString serial = token.value(QStringLiteral("serial")).toString();
        if (serial.isEmpty() || (!initial && serial != expected)) {
            warning = serial.isEmpty() ? QStringLiteral("Не удалось прочитать серийный номер устройства")
                                       : QStringLiteral("Поднесите ранее выбранное устройство");
            continue;
        }
        selected = token;
        warning.clear();
        break;
    }
    m_targetNfc = true;
    m_targetSlot = selected.value(QStringLiteral("slotId")).toULongLong();
    m_targetSerial = selected.value(QStringLiteral("serial")).toString();
    if (m_nfcWarning != warning) {
        m_nfcWarning = warning;
        emit nfcWarningChanged();
    }
    return selected;
}

void TokenSession::clear()
{
    if (m_busy)
        return;
    m_outcome = 0;
    m_result.clear();
    m_objects.clear();
    emit changed();
}

void TokenSession::login(qulonglong slotId, const QString &pin)
{
    if (m_busy)
        return;
    // Запоминаем PIN как ожидающий; onFinished закэширует его только при успехе.
    m_pendingPin = pin.toUtf8();
    m_pendingSlot = slotId;
    m_pendingIsLogin = true;
    run(slotId, pin, /*doLogin*/ true);
}

void TokenSession::preview(qulonglong slotId)
{
    if (m_busy)
        return;
    m_pendingIsLogin = false;
    run(slotId, QString(), /*doLogin*/ false);
}

void TokenSession::nfcRead(qulonglong slotId, const QString &pin)
{
    if (m_busy)
        return;
    m_pendingIsLogin = false; // NFC не запоминает PIN
    run(slotId, pin, /*doLogin*/ true);
}

void TokenSession::forgetLogin()
{
    m_cachedPin.fill('\0');
    m_cachedPin.clear();
    m_cachedSerial.clear();
    m_cachedSlot = 0;
    m_usbObjects.clear();
    m_loggedIn = false;
}

void TokenSession::logout()
{
    if (m_busy)
        return;
    forgetLogin();
    clear();
}

void TokenSession::generateKeyPairCached(qulonglong slotId, const QString &algorithm,
                                         const QString &label)
{
    if (!m_loggedIn || m_targetNfc || m_cachedSlot != slotId
            || m_cachedSerial != expectedSerial(slotId) || m_cachedPin.isEmpty()) {
        m_outcome = -1;
        m_result = QStringLiteral("Сначала войдите по PIN-коду");
        emit changed();
        return;
    }
    generateKeyPair(slotId, QString::fromUtf8(m_cachedPin.constData(), m_cachedPin.size()), algorithm, label);
}

void TokenSession::importCertificateCached(qulonglong slotId, const QString &filePath,
                                           const QString &label)
{
    if (!m_loggedIn || m_targetNfc || m_cachedSlot != slotId
            || m_cachedSerial != expectedSerial(slotId) || m_cachedPin.isEmpty()) {
        m_outcome = -1;
        m_result = QStringLiteral("Сначала войдите по PIN-коду");
        emit changed();
        return;
    }
    importCertificate(slotId, QString::fromUtf8(m_cachedPin.constData(), m_cachedPin.size()), filePath, label);
}

void TokenSession::deleteObjects(qulonglong slotId, const QString &pin,
                                 const QString &idHex, const QString &certificateDerB64,
                                 bool keysToo)
{
    if (m_busy)
        return;
    m_writeRefreshed = false;
    m_pendingIsLogin = false; // не вход — не кэшировать PIN по завершении
    if (!m_getFunctionList) {
        m_outcome = -1;
        m_result = kLibraryMissing;
        emit changed();
        return;
    }
    const QByteArray certificateDer = QByteArray::fromBase64(certificateDerB64.toLatin1());
    if (certificateDer.isEmpty() && (!keysToo || !certificateDerB64.isEmpty())) {
        m_outcome = -1;
        m_result = QStringLiteral("Не выбран объект для удаления");
        emit changed();
        return;
    }

    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    const QFunctionPointer exTok = m_exGetTokenInfoExtended;
    QByteArray pinBytes = pin.toUtf8();
    const QByteArray idBytes = QByteArray::fromHex(idHex.toLatin1());

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, pinBytes, getFunctionList, exTok, idBytes, certificateDer,
                       keysToo]() mutable {
        const WriteOutcome wo = runTokenWrite(getFunctionList, slotId, serial, pinBytes, exTok,
            [&idBytes, &certificateDer, keysToo](CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session) {
                return pkcs11::destroyObjects(fns, session, idBytes, certificateDer, keysToo);
            });
        pinBytes.fill('\0');
        emit finished(wo.outcome, wo.message, wo.objects, wo.refreshed);
    });
}

void TokenSession::deleteObjectsCached(qulonglong slotId, const QString &idHex,
                                       const QString &certificateDerB64, bool keysToo)
{
    if (!m_loggedIn || m_targetNfc || m_cachedSlot != slotId
            || m_cachedSerial != expectedSerial(slotId) || m_cachedPin.isEmpty()) {
        m_outcome = -1;
        m_result = QStringLiteral("Сначала войдите по PIN-коду");
        emit changed();
        return;
    }
    deleteObjects(slotId, QString::fromUtf8(m_cachedPin.constData(), m_cachedPin.size()), idHex,
                  certificateDerB64, keysToo);
}

void TokenSession::deleteCertPublic(qulonglong slotId, const QString &idHex,
                                    const QString &certificateDerB64)
{
    if (m_busy)
        return;
    m_pendingIsLogin = false;
    if (!m_getFunctionList) {
        m_outcome = -1;
        m_result = kLibraryMissing;
        emit changed();
        return;
    }
    const QByteArray certificateDer = QByteArray::fromBase64(certificateDerB64.toLatin1());
    if (certificateDer.isEmpty()) {
        m_outcome = -1;
        m_result = QStringLiteral("Не выбран сертификат для удаления");
        emit changed();
        return;
    }

    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    const QByteArray idBytes = QByteArray::fromHex(idHex.toLatin1());
    const QVariantList keepObjects = m_objects;

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, getFunctionList, idBytes, certificateDer, keepObjects]() {
        QMutexLocker locker(&pkcs11::globalMutex());

        typedef CK_RV (*GetListFn)(CK_FUNCTION_LIST_PREFIX **);
        GetListFn getList = reinterpret_cast<GetListFn>(getFunctionList);
        CK_FUNCTION_LIST_PREFIX *fns = nullptr;
        const bool haveFns = getList(&fns) == CKR_OK && fns && fns->C_Initialize
                && fns->C_Finalize && fns->C_OpenSession && fns->C_CloseSession && fns->C_DestroyObject;
        if (!haveFns) {
            emit finished(-1, QStringLiteral("Библиотека не предоставляет функции сессии"), keepObjects);
            return;
        }

        const CK_RV initRv = fns->C_Initialize(nullptr);
        const bool owns = (initRv == CKR_OK);
        if (!owns && initRv != CKR_CRYPTOKI_ALREADY_INITIALIZED) {
            emit finished(-1, QStringLiteral("C_Initialize: ") + pkcs11::rvMessage(initRv), keepObjects);
            return;
        }

        CK_SESSION_HANDLE session = 0;
        const QString openError = openSelectedSession(fns, slotId, serial,
                                                      CKF_SERIAL_SESSION | CKF_RW_SESSION, session);
        if (!openError.isEmpty()) {
            if (owns)
                fns->C_Finalize(nullptr);
            emit finished(-1, openError, keepObjects);
            return;
        }

        const auto result = pkcs11::destroyObjects(fns, session, idBytes, certificateDer, /*withKeys*/ false);
        // Без входа читаем только публичные объекты.
        const QVariantList objs = pkcs11::listTokenObjects(fns, session, /*loggedIn*/ false);

        fns->C_CloseSession(session);
        if (owns)
            fns->C_Finalize(nullptr);

        emit finished(result.first ? 1 : -1, result.second, objs);
    });
}

void TokenSession::syncWithTokens(const QVariantList &tokens)
{
    m_tokens = tokens;
    // Удаление устройства нельзя пропустить даже во время операции.
    if (m_loggedIn && !usbPresent(m_cachedSlot, m_cachedSerial)) {
        forgetLogin();
        if (!m_targetNfc)
            m_objects.clear();
        emit changed();
    }

    // Снятие подавления с USB-токенов, которых больше нет (физически отключены)
    //    — чтобы после переподключения токен снова появился в списке.
    if (!m_suppressedUsb.isEmpty()) {
        QStringList presentSerials;
        for (int i = 0; i < tokens.size(); ++i)
            presentSerials << tokens.at(i).toMap().value(QStringLiteral("serial")).toString();
        bool pruned = false;
        for (int i = m_suppressedUsb.size() - 1; i >= 0; --i) {
            if (!presentSerials.contains(m_suppressedUsb.at(i))) {
                m_suppressedUsb.removeAt(i);
                pruned = true;
            }
        }
        if (pruned)
            emit changed();
    }
}

void TokenSession::commitNfc(const QVariantMap &token, bool authenticated)
{
    m_nfcToken = token;
    m_nfcObjects = m_objects; // снимок только что прочитанных объектов
    m_nfcAuthenticated = authenticated;
    emit changed();
}

void TokenSession::updateNfcObjects()
{
    if (!m_writeRefreshed || m_nfcToken.isEmpty())
        return;
    m_nfcObjects = m_objects;
    // Все изменяющие NFC-операции, после которых вызывается этот метод,
    // выполняются в аутентифицированной сессии.
    m_nfcAuthenticated = true;
    emit changed();
}

void TokenSession::setNfcLabel(const QString &label)
{
    // После смены метки по NFC токен уже убран (живого чтения нет), поэтому
    // обновляем метку прямо в снимке — она подхватится в деталях и в списке.
    if (m_nfcToken.isEmpty())
        return;
    m_nfcToken.insert(QStringLiteral("label"), label);
    emit changed();
}

void TokenSession::disconnectNfc()
{
    m_nfcToken.clear();
    m_nfcObjects.clear();
    m_nfcCryptoProCertificates.clear();
    m_nfcCryptoProContainers.clear();
    m_nfcAuthenticated = false;
    emit changed();
}

void TokenSession::setNfcCryptoPro(const QVariantList &certificates,
                                   const QVariantList &containers)
{
    m_nfcCryptoProCertificates = certificates;
    m_nfcCryptoProContainers = containers;
    emit changed();
}

void TokenSession::suppressUsb(const QString &serial)
{
    if (serial.isEmpty() || m_suppressedUsb.contains(serial))
        return;
    m_suppressedUsb.append(serial);
    emit changed();
}

void TokenSession::changeUserPin(qulonglong slotId, const QString &oldPin, const QString &newPin)
{
    if (m_busy)
        return;
    if (!m_getFunctionList) {
        m_outcome = -1;
        m_result = kLibraryMissing;
        emit changed();
        return;
    }
    m_pendingIsLogin = false;
    m_invalidateUserPin = true; // меняется PIN пользователя → сбросить кэш при успехе
    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    QByteArray oldB = oldPin.toUtf8();
    QByteArray newB = newPin.toUtf8();
    const QVariantList keepObjects = m_objects;

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, oldB, newB, getFunctionList, keepObjects]() mutable {
        const QPair<int, QString> r = runSessionOp(getFunctionList, slotId, serial,
            [&oldB, &newB](CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE s) {
                // Рутокен требует вход пользователем перед сменой его PIN
                // (иначе C_SetPIN → CKR_USER_NOT_LOGGED_IN = 0x101).
                if (!fns->C_SetPIN || !fns->C_Login || !fns->C_Logout)
                    return qMakePair(false, QStringLiteral("Библиотека не предоставляет функции смены PIN-кода"));
                const CK_RV lr = fns->C_Login(s, CKU_USER,
                        reinterpret_cast<CK_UTF8CHAR *>(oldB.data()), static_cast<CK_ULONG>(oldB.size()));
                if (lr != CKR_OK && lr != CKR_USER_ALREADY_LOGGED_IN)
                    return qMakePair(false, pinRvMessage(lr));
                const CK_RV rv = fns->C_SetPIN(s,
                        reinterpret_cast<CK_UTF8CHAR *>(oldB.data()), static_cast<CK_ULONG>(oldB.size()),
                        reinterpret_cast<CK_UTF8CHAR *>(newB.data()), static_cast<CK_ULONG>(newB.size()));
                fns->C_Logout(s);
                return qMakePair(rv == CKR_OK,
                                 rv == CKR_OK ? QStringLiteral("PIN-код пользователя изменён") : pinRvMessage(rv));
            });
        oldB.fill('\0');
        newB.fill('\0');
        emit finished(r.first, r.second, keepObjects);
    });
}

void TokenSession::changeSoPin(qulonglong slotId, const QString &oldSoPin, const QString &newSoPin)
{
    if (m_busy)
        return;
    if (!m_getFunctionList) {
        m_outcome = -1;
        m_result = kLibraryMissing;
        emit changed();
        return;
    }
    m_pendingIsLogin = false;
    m_invalidateUserPin = false; // меняется PIN администратора → кэш пользователя не трогаем
    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    QByteArray oldB = oldSoPin.toUtf8();
    QByteArray newB = newSoPin.toUtf8();
    const QVariantList keepObjects = m_objects;

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, oldB, newB, getFunctionList, keepObjects]() mutable {
        const QPair<int, QString> r = runSessionOp(getFunctionList, slotId, serial,
            [&oldB, &newB](CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE s) {
                if (!fns->C_Login || !fns->C_Logout || !fns->C_SetPIN)
                    return qMakePair(false, QStringLiteral("Библиотека не предоставляет функции SO"));
                const CK_RV lr = fns->C_Login(s, CKU_SO,
                        reinterpret_cast<CK_UTF8CHAR *>(oldB.data()), static_cast<CK_ULONG>(oldB.size()));
                if (lr != CKR_OK && lr != CKR_USER_ALREADY_LOGGED_IN)
                    return qMakePair(false, pinRvMessage(lr));
                const CK_RV rv = fns->C_SetPIN(s,
                        reinterpret_cast<CK_UTF8CHAR *>(oldB.data()), static_cast<CK_ULONG>(oldB.size()),
                        reinterpret_cast<CK_UTF8CHAR *>(newB.data()), static_cast<CK_ULONG>(newB.size()));
                fns->C_Logout(s);
                return qMakePair(rv == CKR_OK,
                                 rv == CKR_OK ? QStringLiteral("PIN-код администратора изменён") : pinRvMessage(rv));
            });
        oldB.fill('\0');
        newB.fill('\0');
        emit finished(r.first, r.second, keepObjects);
    });
}

void TokenSession::unblockUserPin(qulonglong slotId, const QString &soPin)
{
    if (m_busy)
        return;
    if (!m_getFunctionList || !m_exUnblockUserPin) {
        m_outcome = -1;
        m_result = m_getFunctionList ? QStringLiteral("Библиотека не поддерживает разблокировку PIN-кода")
                                     : kLibraryMissing;
        emit changed();
        return;
    }
    m_pendingIsLogin = false;
    m_invalidateUserPin = false; // PIN пользователя не меняется — кэш входа остаётся валидным
    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    const QFunctionPointer exUnblock = m_exUnblockUserPin;
    QByteArray soB = soPin.toUtf8();
    const QVariantList keepObjects = m_objects;

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, soB, getFunctionList, exUnblock, keepObjects]() mutable {
        const QPair<int, QString> r = runSessionOp(getFunctionList, slotId, serial,
            [&soB, exUnblock](CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE s) {
                ExUnblockUserPINFn unblock = reinterpret_cast<ExUnblockUserPINFn>(exUnblock);
                if (!unblock || !fns->C_Login || !fns->C_Logout)
                    return qMakePair(false, QStringLiteral("Библиотека не предоставляет разблокировку"));
                // Вход администратора (SO), затем сброс счётчика попыток пользователя.
                const CK_RV lr = fns->C_Login(s, CKU_SO,
                        reinterpret_cast<CK_UTF8CHAR *>(soB.data()), static_cast<CK_ULONG>(soB.size()));
                if (lr != CKR_OK && lr != CKR_USER_ALREADY_LOGGED_IN)
                    return qMakePair(false, pinRvMessage(lr));
                const CK_RV rv = unblock(s);
                fns->C_Logout(s);
                return qMakePair(rv == CKR_OK,
                                 rv == CKR_OK ? QStringLiteral("PIN-код пользователя разблокирован") : pinRvMessage(rv));
            });
        soB.fill('\0');
        emit finished(r.first, r.second, keepObjects);
    });
}

void TokenSession::changeTokenLabel(qulonglong slotId, const QString &userPin, const QString &label)
{
    if (m_busy)
        return;
    if (!m_getFunctionList || !m_exSetTokenName) {
        m_outcome = -1;
        m_result = m_getFunctionList ? QStringLiteral("Библиотека не поддерживает смену метки Рутокена")
                                     : kLibraryMissing;
        emit changed();
        return;
    }
    m_pendingIsLogin = false;
    m_invalidateUserPin = false;
    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    const QFunctionPointer exSetName = m_exSetTokenName;
    QByteArray pinB = userPin.toUtf8();
    QByteArray labelB = label.toUtf8();
    const QVariantList keepObjects = m_objects;

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, pinB, labelB, getFunctionList, exSetName, keepObjects]() mutable {
        const QPair<int, QString> r = runSessionOp(getFunctionList, slotId, serial,
            [&pinB, &labelB, exSetName](CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE s) {
                ExSetTokenNameFn setName = reinterpret_cast<ExSetTokenNameFn>(exSetName);
                if (!setName || !fns->C_Login || !fns->C_Logout)
                    return qMakePair(false, QStringLiteral("Библиотека не предоставляет смену метки"));
                // C_EX_SetTokenName требует аутентификацию пользователя (не SO).
                const CK_RV lr = fns->C_Login(s, CKU_USER,
                        reinterpret_cast<CK_UTF8CHAR *>(pinB.data()), static_cast<CK_ULONG>(pinB.size()));
                if (lr != CKR_OK && lr != CKR_USER_ALREADY_LOGGED_IN)
                    return qMakePair(false, pinRvMessage(lr));
                const CK_RV rv = setName(s,
                        reinterpret_cast<CK_UTF8CHAR *>(labelB.data()), static_cast<CK_ULONG>(labelB.size()));
                fns->C_Logout(s);
                return qMakePair(rv == CKR_OK,
                                 rv == CKR_OK ? QStringLiteral("Метка Рутокена изменена") : pinRvMessage(rv));
            });
        pinB.fill('\0');
        emit finished(r.first, r.second, keepObjects);
    });
}

void TokenSession::generateKeyPair(qulonglong slotId, const QString &pin,
                                   const QString &algorithm, const QString &label)
{
    if (m_busy)
        return;
    m_writeRefreshed = false;
    m_pendingIsLogin = false; // не вход — не кэшировать PIN по завершении
    if (!m_getFunctionList) {
        m_outcome = -1;
        m_result = kLibraryMissing;
        emit changed();
        return;
    }

    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    const QFunctionPointer exTok = m_exGetTokenInfoExtended;
    QByteArray pinBytes = pin.toUtf8();

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, pinBytes, getFunctionList, exTok, algorithm, label]() mutable {
        const WriteOutcome wo = runTokenWrite(getFunctionList, slotId, serial, pinBytes, exTok,
            [&algorithm, &label](CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session) {
                if (!fns->C_GenerateKeyPair)
                    return qMakePair(false, QStringLiteral("Библиотека не предоставляет C_GenerateKeyPair"));
                const pkcs11::KeygenResult gen = pkcs11::generateKeyPair(fns, session, algorithm, label);
                return qMakePair(gen.ok, gen.message);
            });
        pinBytes.fill('\0');
        emit finished(wo.outcome, wo.message, wo.objects, wo.refreshed);
    });
}

void TokenSession::importCertificate(qulonglong slotId, const QString &pin,
                                     const QString &filePath, const QString &label)
{
    if (m_busy)
        return;
    m_writeRefreshed = false;
    m_pendingIsLogin = false; // не вход — не кэшировать PIN по завершении
    if (!m_getFunctionList) {
        m_outcome = -1;
        m_result = kLibraryMissing;
        emit changed();
        return;
    }

    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    const QFunctionPointer exTok = m_exGetTokenInfoExtended;
    QByteArray pinBytes = pin.toUtf8();

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, pinBytes, getFunctionList, exTok, filePath, label]() mutable {
        const WriteOutcome wo = runTokenWrite(getFunctionList, slotId, serial, pinBytes, exTok,
            [&filePath, &label](CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session) {
                if (!fns->C_CreateObject)
                    return qMakePair(false, QStringLiteral("Библиотека не предоставляет C_CreateObject"));
                const pkcs11::ImportResult imp =
                        pkcs11::importCertificateFromFile(fns, session, filePath, label);
                return qMakePair(imp.ok, imp.message);
            });
        pinBytes.fill('\0');
        emit finished(wo.outcome, wo.message, wo.objects, wo.refreshed);
    });
}

void TokenSession::createCsr(qulonglong slotId, const QString &pin, const QString &idHex,
                             const QString &commonName, const QString &organization,
                             const QString &organizationUnit, const QString &country,
                             const QString &locality, const QString &state,
                             const QString &email)
{
    if (m_busy)
        return;
    m_writeRefreshed = false;
    m_pendingIsLogin = false; // не вход — не кэшировать PIN по завершении
    if (!m_getFunctionList) {
        m_outcome = -1;
        m_result = kLibraryMissing;
        emit changed();
        return;
    }

    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    m_lastCsr.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    const QFunctionPointer exTok = m_exGetTokenInfoExtended;
    QByteArray pinBytes = pin.toUtf8();
    const QByteArray idBytes = QByteArray::fromHex(idHex.toLatin1());

    pkcs11::CsrDn dn;
    dn.commonName = commonName;
    dn.organization = organization;
    dn.organizationUnit = organizationUnit;
    dn.country = country;
    dn.locality = locality;
    dn.state = state;
    dn.email = email;

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, pinBytes, getFunctionList, exTok, idBytes, dn]() mutable {
        QString pem;
        const WriteOutcome wo = runTokenWrite(getFunctionList, slotId, serial, pinBytes, exTok,
            [&idBytes, &dn, &pem](CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session) {
                const pkcs11::CsrResult r = pkcs11::createCsr(fns, session, idBytes, dn);
                if (r.ok)
                    pem = r.pem;
                return qMakePair(r.ok, r.message);
            });
        pinBytes.fill('\0');
        emit csrFinished(wo.outcome, wo.message, pem);
    });
}

void TokenSession::createCsrCached(qulonglong slotId, const QString &idHex,
                                   const QString &commonName, const QString &organization,
                                   const QString &organizationUnit, const QString &country,
                                   const QString &locality, const QString &state,
                                   const QString &email)
{
    if (!m_loggedIn || m_targetNfc || m_cachedSlot != slotId
            || m_cachedSerial != expectedSerial(slotId) || m_cachedPin.isEmpty()) {
        m_outcome = -1;
        m_result = QStringLiteral("Сначала войдите по PIN-коду");
        emit changed();
        return;
    }
    createCsr(slotId, QString::fromUtf8(m_cachedPin.constData(), m_cachedPin.size()), idHex,
              commonName, organization, organizationUnit, country, locality, state, email);
}

void TokenSession::signCms(qulonglong slotId, const QString &pin,
                           const QString &idHex, const QString &certificateDerB64,
                           const QString &sourcePath, bool detached,
                           const QString &outputDir, const QString &outputName)
{
    if (m_busy)
        return;
    m_pendingIsLogin = false;
    if (!m_getFunctionList) {
        m_outcome = -1;
        m_result = kLibraryMissing;
        emit changed();
        return;
    }
    if (!m_exPkcs7Sign || !m_exFreeBuffer) {
        m_outcome = -1;
        m_result = QStringLiteral(
            "Библиотека Рутокен не предоставляет CMS-функции C_EX_PKCS7Sign/C_EX_FreeBuffer");
        emit changed();
        return;
    }

    m_busy = true;
    m_outcome = 0;
    m_result.clear();
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    const QFunctionPointer exTok = m_exGetTokenInfoExtended;
    const QFunctionPointer exSign = m_exPkcs7Sign;
    const QFunctionPointer exFree = m_exFreeBuffer;
    QByteArray pinBytes = pin.toUtf8();
    const QByteArray idBytes = QByteArray::fromHex(idHex.toLatin1());
    const QByteArray certificateDer = QByteArray::fromBase64(certificateDerB64.toLatin1());

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, pinBytes, getFunctionList, exTok, exSign, exFree,
                       idBytes, certificateDer, sourcePath, detached,
                       outputDir, outputName]() mutable {
        const WriteOutcome wo = runTokenWrite(getFunctionList, slotId, serial, pinBytes, exTok,
            [exSign, exFree, &idBytes, &certificateDer, &sourcePath, detached,
             &outputDir, &outputName](CK_FUNCTION_LIST_PREFIX *fns,
                                      CK_SESSION_HANDLE session) {
                const pkcs11::CmsResult cms =
                    pkcs11::signFileCms(fns, session, exSign, exFree, idBytes,
                                        certificateDer, sourcePath, detached,
                                        outputDir, outputName);
                return qMakePair(cms.ok, cms.message);
            });
        pinBytes.fill('\0');
        emit finished(wo.outcome, wo.message, wo.objects, wo.refreshed);
    });
}

void TokenSession::signCmsCached(qulonglong slotId, const QString &idHex,
                                 const QString &certificateDerB64,
                                 const QString &sourcePath, bool detached,
                                 const QString &outputDir, const QString &outputName)
{
    if (!m_loggedIn || m_targetNfc || m_cachedSlot != slotId
            || m_cachedSerial != expectedSerial(slotId) || m_cachedPin.isEmpty()) {
        m_outcome = -1;
        m_result = QStringLiteral("Сначала войдите по PIN-коду");
        emit changed();
        return;
    }
    signCms(slotId, QString::fromUtf8(m_cachedPin.constData(), m_cachedPin.size()),
            idHex, certificateDerB64, sourcePath, detached, outputDir, outputName);
}

void TokenSession::run(qulonglong slotId, const QString &pin, bool doLogin)
{
    if (m_busy)
        return;
    if (!m_getFunctionList) {
        m_pendingIsLogin = false; // вход не состоится — не кэшировать
        if (doLogin) {
            m_outcome = -1;
            m_result = kLibraryMissing;
            emit changed();
        }
        return;
    }

    m_busy = true;
    if (doLogin) {
        m_outcome = 0;
        m_result.clear();
    }
    emit changed();

    const QFunctionPointer getFunctionList = m_getFunctionList;
    const QFunctionPointer exTok = m_exGetTokenInfoExtended;
    QByteArray pinBytes = pin.toUtf8();

    const QString serial = expectedSerial(slotId);
    QtConcurrent::run([this, slotId, serial, pinBytes, getFunctionList, exTok, doLogin]() mutable {
        int outcome = doLogin ? -1 : 0;
        QString message;
        QVariantList objects;

        typedef CK_RV (*GetListFn)(CK_FUNCTION_LIST_PREFIX **);
        GetListFn getList = reinterpret_cast<GetListFn>(getFunctionList);
        CK_FUNCTION_LIST_PREFIX *fns = nullptr;

        QMutexLocker locker(&pkcs11::globalMutex());

        const bool haveBasics = getList(&fns) == CKR_OK && fns && fns->C_Initialize
                && fns->C_Finalize && fns->C_OpenSession && fns->C_CloseSession;
        const bool haveLogin = fns && fns->C_Login && fns->C_Logout;
        if (!haveBasics || (doLogin && !haveLogin)) {
            pinBytes.fill('\0');
            emit finished(doLogin ? -1 : 0,
                          doLogin ? QStringLiteral("Библиотека не предоставляет функции сессии") : QString(),
                          QVariantList());
            return;
        }

        const CK_RV initRv = fns->C_Initialize(nullptr);
        const bool owns = (initRv == CKR_OK);
        if (!owns && initRv != CKR_CRYPTOKI_ALREADY_INITIALIZED) {
            pinBytes.fill('\0');
            emit finished(doLogin ? -1 : 0,
                          doLogin ? QStringLiteral("C_Initialize: ") + pkcs11::rvMessage(initRv) : QString(),
                          QVariantList());
            return;
        }

        CK_SESSION_HANDLE session = 0;
        const QString openError = openSelectedSession(fns, slotId, serial,
                                                      CKF_SERIAL_SESSION, session);
        if (!openError.isEmpty()) {
            if (owns)
                fns->C_Finalize(nullptr);
            pinBytes.fill('\0');
            emit finished(-1, openError,
                          QVariantList());
            return;
        }

        bool loggedIn = false;
        if (doLogin) {
            const CK_RV rv = fns->C_Login(session, CKU_USER,
                              reinterpret_cast<CK_UTF8CHAR *>(pinBytes.data()),
                              static_cast<CK_ULONG>(pinBytes.size()));
            if (rv == CKR_OK || rv == CKR_USER_ALREADY_LOGGED_IN) {
                loggedIn = true;
                outcome = 1;
                message = QStringLiteral("PIN-код верный — вход выполнен");
            } else {
                message = loginErrorMessage(fns, static_cast<CK_SLOT_ID>(slotId), rv,
                                            reinterpret_cast<ExGetTokenInfoExtendedFn>(exTok));
            }
        }

        // Сертификаты видны без входа; ключи — только в залогиненной сессии.
        if (!doLogin || loggedIn)
            objects = pkcs11::listTokenObjects(fns, session, loggedIn);

        if (loggedIn)
            fns->C_Logout(session);
        fns->C_CloseSession(session);
        if (owns)
            fns->C_Finalize(nullptr);

        pinBytes.fill('\0');
        emit finished(outcome, message, objects);
    });
}

void TokenSession::onFinished(int outcome, const QString &message, const QVariantList &objects,
                              bool refreshed)
{
    m_writeRefreshed = refreshed;
    m_busy = false;
    m_outcome = outcome;
    m_result = message;
    m_objects = objects;

    // Кэшируем PIN только для успешного входа (login), не для генерации/импорта.
    if (m_pendingIsLogin) {
        if (outcome == 1 && !m_targetNfc && usbPresent(m_pendingSlot, m_targetSerial)) {
            m_cachedSerial = m_targetSerial;
            m_cachedPin = m_pendingPin;
            m_cachedSlot = m_pendingSlot;
            m_loggedIn = true;
        } else {
            forgetLogin();
        }
        m_pendingPin.fill('\0');
        m_pendingPin.clear();
        m_pendingIsLogin = false;
    }

    // Успешная смена/сброс пользовательского PIN делает запомненный вход невалидным.
    if (m_invalidateUserPin) {
        m_invalidateUserPin = false;
        if (outcome == 1)
            forgetLogin();
    }
    if (!m_targetNfc) {
        if (!usbPresent(m_targetSlot, m_targetSerial))
            m_objects.clear();
        if (m_loggedIn)
            m_usbObjects = m_objects;
    }

    emit changed();
}

void TokenSession::onCsrFinished(int outcome, const QString &message, const QString &pem)
{
    // CSR не меняет объекты токена и не трогает запомненный вход — только результат
    // и PEM. (Собственный завершатель, чтобы не смешивать с onFinished/finished.)
    m_busy = false;
    m_outcome = outcome;
    m_result = message;
    if (outcome == 1)
        m_lastCsr = pem;
    emit changed();
}

QString TokenSession::defaultExportDir()
{
    QString dir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (dir.isEmpty())
        dir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (dir.isEmpty())
        dir = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    return dir;
}

QString TokenSession::exportCertificate(const QString &derB64, const QString &format,
                                        const QString &dirPath, const QString &baseName)
{
    const QByteArray der = QByteArray::fromBase64(derB64.toLatin1());
    if (der.isEmpty())
        return QStringLiteral("Экспорт: пустое тело сертификата");

    const bool pemFormat = format.compare(QStringLiteral("pem"), Qt::CaseInsensitive) == 0;
    const QString ext = pemFormat ? QStringLiteral(".pem") : QStringLiteral(".der");

    // Безопасное имя файла (без пути); убираем уже присутствующее расширение.
    QString safe;
    for (int i = 0; i < baseName.size(); ++i) {
        const QChar c = baseName.at(i);
        if (c.isLetterOrNumber() || c == QLatin1Char('.') || c == QLatin1Char('_')
                || c == QLatin1Char('-') || c == QLatin1Char(' '))
            safe.append(c);
    }
    safe = safe.trimmed();
    if (safe.endsWith(QStringLiteral(".pem"), Qt::CaseInsensitive)
            || safe.endsWith(QStringLiteral(".der"), Qt::CaseInsensitive))
        safe.chop(4);
    if (safe.isEmpty())
        safe = QStringLiteral("certificate");

    QString dir = dirPath.trimmed();
    if (dir.isEmpty())
        dir = defaultExportDir();
    QDir().mkpath(dir);

    const QString path = dir + QLatin1Char('/') + safe + ext;

    QByteArray payload;
    if (pemFormat) {
        // PEM формируем вручную (не через QSslCertificate) — работает и для ГОСТ.
        payload = "-----BEGIN CERTIFICATE-----\n";
        const QByteArray b64 = der.toBase64();
        for (int i = 0; i < b64.size(); i += 64)
            payload += b64.mid(i, 64) + '\n';
        payload += "-----END CERTIFICATE-----\n";
    } else {
        payload = der;
    }

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(payload) != payload.size())
        return QStringLiteral("Не удалось записать ") + path;
    file.close();

    return QStringLiteral("Сохранено: ") + path;
}

QString TokenSession::saveCsrToFile(const QString &pem, const QString &dirPath,
                                    const QString &baseName)
{
    if (pem.isEmpty())
        return QStringLiteral("Нет запроса для сохранения");

    // Безопасное имя файла (без пути); нормализуем расширение .csr.
    QString safe;
    for (int i = 0; i < baseName.size(); ++i) {
        const QChar c = baseName.at(i);
        if (c.isLetterOrNumber() || c == QLatin1Char('.') || c == QLatin1Char('_')
                || c == QLatin1Char('-') || c == QLatin1Char(' '))
            safe.append(c);
    }
    safe = safe.trimmed();
    if (safe.endsWith(QStringLiteral(".csr"), Qt::CaseInsensitive)
            || safe.endsWith(QStringLiteral(".pem"), Qt::CaseInsensitive))
        safe.chop(4);
    if (safe.isEmpty())
        safe = QStringLiteral("request");

    QString dir = dirPath.trimmed();
    if (dir.isEmpty())
        dir = defaultExportDir();
    QDir().mkpath(dir);

    const QString path = dir + QLatin1Char('/') + safe + QStringLiteral(".csr");
    const QByteArray payload = pem.toUtf8();

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(payload) != payload.size())
        return QStringLiteral("Не удалось записать ") + path;
    file.close();

    return QStringLiteral("Сохранено: ") + path;
}
