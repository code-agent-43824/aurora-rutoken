#include "pkcs11_tokens.h"
#include "pkcs11_errors.h"
#include "pkcs11_minimal.h"

#include <QtCore/QStringList>
#include <QtCore/QVariantMap>
#include <QtCore/QVector>

#include <climits>

namespace {

QString fixedText(const CK_UTF8CHAR *value, int size)
{
    QByteArray bytes(reinterpret_cast<const char *>(value), size);
    while (!bytes.isEmpty() && (bytes.endsWith(' ') || bytes.endsWith('\0')))
        bytes.chop(1);
    return QString::fromUtf8(bytes).trimmed();
}

QString versionText(const CK_VERSION &v)
{
    return QStringLiteral("%1.%2")
        .arg(static_cast<int>(v.major))
        .arg(static_cast<int>(v.minor));
}

} // namespace

namespace pkcs11 {

bool matchesSerial(CK_FUNCTION_LIST_PREFIX *functions, unsigned long slotId, const QString &expected)
{
    CK_TOKEN_INFO info = {};
    return !expected.isEmpty() && functions && functions->C_GetTokenInfo
            && functions->C_GetTokenInfo(slotId, &info) == CKR_OK
            && fixedText(info.serialNumber, sizeof(info.serialNumber)) == expected;
}

QString connectionType(const QString &slotName)
{
    // Реальные имена PC/SC-ридеров на ОС Аврора (подтверждено на устройстве
    // владельца 2026-07-20):
    //   NFC: "ifd-nfcd-handler 00 00"   → содержит "nfc"
    //   USB: "Aktiv Rutoken ECP 00 00"  → содержит "aktiv"/"rutoken"
    // Порядок важен: NFC-ридер несёт признак "nfc", проверяем его первым.
    const QString low = slotName.toLower();
    if (low.contains(QStringLiteral("nfc")) || low.contains(QStringLiteral("contactless")))
        return QStringLiteral("NFC");
    if (low.contains(QStringLiteral("aktiv")) || low.contains(QStringLiteral("rutoken"))
            || low.contains(QStringLiteral("ccid")) || low.contains(QStringLiteral("usb")))
        return QStringLiteral("USB");
    return QString();
}

QString listConnectedTokens(CK_FUNCTION_LIST_PREFIX *functions, QVariantList &cards)
{
    if (!functions || !functions->C_GetSlotList || !functions->C_GetSlotInfo
            || !functions->C_GetTokenInfo)
        return QStringLiteral("Библиотека не предоставляет функции опроса устройств");

    CK_ULONG count = 0;
    CK_RV rv = functions->C_GetSlotList(CK_TRUE_VALUE, nullptr, &count);
    if (rv != CKR_OK)
        return QStringLiteral("C_GetSlotList: ") + rvMessage(rv);
    if (count == 0) {
        cards.clear();
        return QString();
    }
    if (count > INT_MAX / sizeof(CK_SLOT_ID))
        return QStringLiteral("Слишком много слотов PKCS#11");

    QVector<CK_SLOT_ID> slotIds(static_cast<int>(count));
    rv = functions->C_GetSlotList(CK_TRUE_VALUE, slotIds.data(), &count);
    if (rv != CKR_OK)
        return QStringLiteral("C_GetSlotList: ") + rvMessage(rv);
    if (count > static_cast<CK_ULONG>(slotIds.size()))
        return QStringLiteral("Изменилось число слотов PKCS#11");

    QVariantList out;
    for (CK_ULONG i = 0; i < count; ++i) {
        const CK_SLOT_ID id = slotIds[static_cast<int>(i)];

        CK_SLOT_INFO slotInfo = {};
        rv = functions->C_GetSlotInfo(id, &slotInfo);
        if (rv != CKR_OK)
            return QStringLiteral("C_GetSlotInfo: ") + rvMessage(rv);
        const QString slotName = fixedText(slotInfo.slotDescription, sizeof(slotInfo.slotDescription));
        const QString connection = connectionType(slotName);

        CK_TOKEN_INFO tokenInfo = {};
        rv = functions->C_GetTokenInfo(id, &tokenInfo);
        if (rv != CKR_OK)
            return QStringLiteral("C_GetTokenInfo: ") + rvMessage(rv);

        QStringList flags;
        if (tokenInfo.flags & CKF_TOKEN_INITIALIZED)
            flags << QStringLiteral("инициализирован");
        if (tokenInfo.flags & CKF_LOGIN_REQUIRED)
            flags << QStringLiteral("нужен вход (PIN-код)");
        if (tokenInfo.flags & CKF_USER_PIN_INITIALIZED)
            flags << QStringLiteral("PIN-код пользователя задан");
        if (tokenInfo.flags & CKF_WRITE_PROTECTED)
            flags << QStringLiteral("защита записи");

        QVariantMap card;
        card.insert(QStringLiteral("label"), fixedText(tokenInfo.label, sizeof(tokenInfo.label)));
        card.insert(QStringLiteral("serial"), fixedText(tokenInfo.serialNumber, sizeof(tokenInfo.serialNumber)));
        card.insert(QStringLiteral("model"), fixedText(tokenInfo.model, sizeof(tokenInfo.model)));
        card.insert(QStringLiteral("manufacturer"), fixedText(tokenInfo.manufacturerID, sizeof(tokenInfo.manufacturerID)));
        card.insert(QStringLiteral("connection"), connection);
        card.insert(QStringLiteral("slotName"), slotName);
        card.insert(QStringLiteral("slotId"), QVariant::fromValue<qulonglong>(id));
        card.insert(QStringLiteral("firmware"), versionText(tokenInfo.firmwareVersion));
        card.insert(QStringLiteral("hardware"), versionText(tokenInfo.hardwareVersion));
        card.insert(QStringLiteral("flags"), flags.join(QStringLiteral(", ")));
        card.insert(QStringLiteral("present"), true);
        out.append(card);
    }

    cards.swap(out);
    return QString();
}

} // namespace pkcs11
