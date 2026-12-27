#include "pkcs11_objects.h"
#include "pkcs11_errors.h"
#include "pkcs11_certimport.h"
#include "pkcs11_query.h"

#include <QtCore/QByteArray>
#include <QtCore/QDateTime>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QVariantMap>
#include <QtCore/QVector>
#include <QtNetwork/QSslCertificate>

namespace {

const QString kSource = QStringLiteral("PKCS#11");

using pkcs11::readByteAttr;

bool readUlongAttr(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session,
                   CK_OBJECT_HANDLE obj, CK_ATTRIBUTE_TYPE type, CK_ULONG &out)
{
    CK_ATTRIBUTE attr;
    attr.type = type;
    attr.pValue = &out;
    attr.ulValueLen = sizeof(out);
    return fns->C_GetAttributeValue(session, obj, &attr, 1) == CKR_OK
            && attr.ulValueLen == sizeof(out);
}

QString keyTypeName(CK_ULONG keyType)
{
    switch (keyType) {
    case CKK_RSA: return QStringLiteral("RSA");
    case CKK_EC: return QStringLiteral("EC");
    case CKK_GOSTR3410: return QStringLiteral("ГОСТ Р 34.10-2012 (256)");
    case CKK_GOSTR3410_512: return QStringLiteral("ГОСТ Р 34.10-2012 (512)");
    default: return QStringLiteral("тип 0x%1").arg(static_cast<qulonglong>(keyType), 0, 16);
    }
}

QString labelOf(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE session, CK_OBJECT_HANDLE obj)
{
    return QString::fromUtf8(readByteAttr(fns, session, obj, CKA_LABEL));
}

// CKA_ID для показа: если первые (до) 3 байта — печатные ASCII, считаем его
// текстовым и выводим целиком как текст, заменяя любые непечатные байты на «.»;
// иначе — hex. По просьбе владельца (часто CKA_ID у Рутокена текстовый).
QString displayId(const QByteArray &id)
{
    if (id.isEmpty())
        return QString();
    const int probe = qMin(3, id.size());
    for (int i = 0; i < probe; ++i) {
        const unsigned char c = static_cast<unsigned char>(id.at(i));
        if (c < 0x20 || c > 0x7e)
            return QString::fromLatin1(id.toHex());
    }
    QString text;
    text.reserve(id.size());
    for (int i = 0; i < id.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(id.at(i));
        const bool printable = (c >= 0x20 && c <= 0x7e);
        text.append(QChar(static_cast<ushort>(printable ? c : '.')));
    }
    return text;
}

QString firstInfo(const QStringList &values)
{
    return values.isEmpty() ? QString() : values.first();
}

// Разобрать тело сертификата (DER X.509) и заполнить commonName/issuer/expiry.
// Возвращает true, если удалось извлечь хоть одно поле (иначе — fallback на
// CKA_LABEL на стороне вызывающего; например, для ГОСТ без поддержки в OpenSSL).
bool parseCertificate(const QByteArray &der, QString &commonName, QString &issuer,
                      QString &expiry, qint64 &notAfterMs, bool &expired,
                      const QDateTime &nowUtc)
{
    notAfterMs = 0;
    expired = false;
    if (der.isEmpty())
        return false;
    const QSslCertificate cert(der, QSsl::Der);
    if (cert.isNull())
        return false;

    commonName = firstInfo(cert.subjectInfo(QSslCertificate::CommonName));
    issuer = firstInfo(cert.issuerInfo(QSslCertificate::CommonName));
    if (issuer.isEmpty())
        issuer = firstInfo(cert.issuerInfo(QSslCertificate::Organization));

    const QDateTime notAfter = cert.expiryDate();
    if (notAfter.isValid()) {
        const QDateTime notAfterUtc = notAfter.toUTC();
        expiry = notAfterUtc.toString(QStringLiteral("yyyy-MM-dd"));
        notAfterMs = notAfterUtc.toMSecsSinceEpoch();
        expired = nowUtc > notAfterUtc;
    }

    return !commonName.isEmpty() || !issuer.isEmpty() || notAfter.isValid();
}

QVariantMap makeKey(const QString &idHex, const QString &idText, const QString &label,
                    const QString &keyType, CK_OBJECT_CLASS cls)
{
    QVariantMap key;
    key.insert(QStringLiteral("idHex"), idHex);
    key.insert(QStringLiteral("idText"), idText);
    key.insert(QStringLiteral("label"), label);
    key.insert(QStringLiteral("keyType"), keyType);
    key.insert(QStringLiteral("keyClass"),
               cls == CKO_PRIVATE_KEY ? QStringLiteral("закрытый ключ")
                                      : QStringLiteral("открытый ключ"));
    key.insert(QStringLiteral("source"), kSource);
    return key;
}

} // namespace

namespace pkcs11 {

QVariantList listTokenObjects(CK_FUNCTION_LIST_PREFIX *fns, unsigned long sessionHandle, bool loggedIn)
{
    QVariantList out;
    if (!fns || !fns->C_FindObjectsInit || !fns->C_FindObjects || !fns->C_FindObjectsFinal
            || !fns->C_GetAttributeValue)
        return out;

    const CK_SESSION_HANDLE session = static_cast<CK_SESSION_HANDLE>(sessionHandle);
    const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
    QVariantList activeCertificates;
    QVariantList expiredCertificates;

    // Ключи читаем только в залогиненной сессии: приватные ключи не видны без
    // входа, а до входа наличие ключа у сертификата неизвестно.
    struct KeyEntry { QString idHex; QVariantMap map; bool consumed; };
    QVector<KeyEntry> keys;
    if (loggedIn) {
        const CK_OBJECT_CLASS keyClasses[2] = { CKO_PRIVATE_KEY, CKO_PUBLIC_KEY };
        for (int k = 0; k < 2; ++k) {
            QVector<CK_OBJECT_HANDLE> handles;
            if (!findByClass(fns, session, keyClasses[k], handles))
                return QVariantList();
            for (int i = 0; i < handles.size(); ++i) {
                const CK_OBJECT_HANDLE obj = handles.at(i);
                const QByteArray id = readByteAttr(fns, session, obj, CKA_ID);
                const QString idHex = QString::fromLatin1(id.toHex());
                const QString idText = displayId(id);
                const QString label = labelOf(fns, session, obj);
                CK_ULONG keyType = 0;
                const QString keyTypeStr = readUlongAttr(fns, session, obj, CKA_KEY_TYPE, keyType)
                        ? keyTypeName(keyType) : QString();
                KeyEntry entry;
                entry.idHex = idHex;
                entry.map = makeKey(idHex, idText, label, keyTypeStr, keyClasses[k]);
                entry.consumed = false;
                keys.append(entry);
            }
        }
    }

    // Сертификаты — верхний уровень. Описание берём из разобранного тела X.509
    // (Common Name / Issuer / срок истечения), fallback — CKA_LABEL.
    QSet<QString> shownCertificates;
    QVector<CK_OBJECT_HANDLE> certs;
    if (!findByClass(fns, session, CKO_CERTIFICATE, certs))
        return QVariantList();
    for (int i = 0; i < certs.size(); ++i) {
        const CK_OBJECT_HANDLE obj = certs.at(i);
        const QByteArray id = readByteAttr(fns, session, obj, CKA_ID);
        const QString idHex = QString::fromLatin1(id.toHex());
        const QByteArray der = readByteAttr(fns, session, obj, CKA_VALUE);

        // Точные копии одного сертификата (тот же DER под тем же CKA_ID) — один
        // объект и одна строка; удаление уберёт все копии. docs/OBJECT_MODEL.md,
        // раздел 2.
        const QString derB64 = QString::fromLatin1(der.toBase64());
        const QString copyKey = idHex + QLatin1Char('|') + derB64;
        if (shownCertificates.contains(copyKey))
            continue;
        shownCertificates.insert(copyKey);

        const QString idText = displayId(id);
        const QString label = labelOf(fns, session, obj);
        QString commonName, issuer, expiry;
        qint64 notAfterMs = 0;
        bool expired = false;
        const bool parsed = parseCertificate(
            der, commonName, issuer, expiry, notAfterMs, expired, nowUtc);

        // Ключи пары — дочерние объекты КАЖДОГО её сертификата: на одной паре
        // может лежать несколько сертификатов (например, перевыпущенный), и
        // подписывать можно любым из них. Отдельной карточкой пара тогда не
        // показывается.
        QVariantList certKeys;
        if (loggedIn && !idHex.isEmpty()) {
            for (int j = 0; j < keys.size(); ++j) {
                if (keys[j].idHex == idHex) {
                    keys[j].consumed = true;
                    certKeys.append(keys[j].map);
                }
            }
        }

        QVariantMap cert;
        cert.insert(QStringLiteral("kind"), QStringLiteral("certificate"));
        cert.insert(QStringLiteral("commonName"), commonName);
        cert.insert(QStringLiteral("issuer"), issuer);
        cert.insert(QStringLiteral("expiry"), expiry);
        cert.insert(QStringLiteral("notAfterMs"), notAfterMs);
        cert.insert(QStringLiteral("expired"), expired);
        cert.insert(QStringLiteral("parsed"), parsed);
        cert.insert(QStringLiteral("idHex"), idHex);
        cert.insert(QStringLiteral("idText"), idText);
        cert.insert(QStringLiteral("label"), label);
        cert.insert(QStringLiteral("derB64"), derB64); // для экспорта
        // Отпечаток открытого ключа: по нему ключевой контейнер КриптоПро
        // связывается со своим сертификатом и не показывается отдельной строкой.
        cert.insert(QStringLiteral("publicKeyHex"), QString::fromLatin1(
                        pkcs11::publicKeyFromCertificate(der).toHex()));
        cert.insert(QStringLiteral("source"), kSource);
        cert.insert(QStringLiteral("keysKnown"), loggedIn);
        cert.insert(QStringLiteral("hasKey"), !certKeys.isEmpty());
        cert.insert(QStringLiteral("keys"), certKeys);
        if (expired)
            expiredCertificates.append(cert);
        else
            activeCertificates.append(cert);
    }

    // Действующие сертификаты идут первыми. Отдельные ключи остаются между
    // группами, поэтому все просроченные сертификаты оказываются внизу.
    out.append(activeCertificates);

    // Ключи без сертификата — на верхний уровень (только когда вошли), но
    // ключевая ПАРА показывается ОДНОЙ карточкой: закрытый и открытый ключ одной
    // пары — это один физический объект, а не два. Принадлежность одной паре
    // устанавливается дёшево, по совпадению CKA_ID: атрибут уже получен при
    // перечислении, носитель для этого не опрашивается. Ключи без CKA_ID
    // сгруппировать не с чем, каждый идёт своей карточкой.
    //
    // Карточка называет, что именно нашли: «ключевая пара», либо «только
    // закрытый ключ» / «только открытый ключ», если второй половины нет. Ключи,
    // у которых есть сертификат, сюда не попадают вовсе — они уже показаны его
    // дочерними объектами. Правило целиком — docs/OBJECT_MODEL.md, раздел 2.
    struct Pair { int titleKey; bool hasPrivate; bool hasPublic; };
    QHash<QString, int> pairByIdHex;
    QVector<Pair> pairs;
    for (int j = 0; j < keys.size(); ++j) {
        if (keys[j].consumed)
            continue;
        const QString idHex = keys[j].idHex;
        int index = idHex.isEmpty() ? -1 : pairByIdHex.value(idHex, -1);
        if (index < 0) {
            index = pairs.size();
            Pair created = { j, false, false };
            pairs.append(created);
            if (!idHex.isEmpty())
                pairByIdHex.insert(idHex, index);
        }
        const QString keyClass = keys[j].map.value(QStringLiteral("keyClass")).toString();
        if (keyClass == QStringLiteral("закрытый ключ"))
            pairs[index].hasPrivate = true;
        else
            pairs[index].hasPublic = true;
        // Метка есть только у закрытого ключа: у открытого CKA_LABEL пуст.
        // Заголовок карточки берём у того ключа, у которого метка есть.
        const QString label = keys[j].map.value(QStringLiteral("label")).toString();
        const QString titleLabel = keys[pairs.at(index).titleKey].map
                .value(QStringLiteral("label")).toString();
        if (!label.isEmpty() && titleLabel.isEmpty())
            pairs[index].titleKey = j;
    }
    for (int index = 0; index < pairs.size(); ++index) {
        const Pair &pair = pairs.at(index);
        QVariantMap row = keys[pair.titleKey].map;
        row.insert(QStringLiteral("kind"), QStringLiteral("key"));
        row.insert(QStringLiteral("keyClass"),
                   pair.hasPrivate && pair.hasPublic
                   ? QStringLiteral("ключевая пара")
                   : (pair.hasPrivate ? QStringLiteral("только закрытый ключ")
                                      : QStringLiteral("только открытый ключ")));
        out.append(row);
    }

    out.append(expiredCertificates);
    return out;
}

QPair<bool, QString> destroyObjects(CK_FUNCTION_LIST_PREFIX *fns, unsigned long session,
                                    const QByteArray &idBytes, const QByteArray &certificateDer,
                                    bool withKeys)
{
    if (!fns || !fns->C_DestroyObject || !fns->C_GetAttributeValue
            || idBytes.isEmpty() || (certificateDer.isEmpty() && !withKeys))
        return qMakePair(false, QStringLiteral("Удаление недоступно"));

    // Сначала проверяем весь набор. Вычитание результатов двух независимых
    // поисков могло принять пропущенный сертификат за ключ.
    CK_ATTRIBUTE filter = {CKA_ID, const_cast<char *>(idBytes.constData()),
                           static_cast<CK_ULONG>(idBytes.size())};
    QVector<CK_OBJECT_HANDLE> objects;
    if (!findObjects(fns, session, &filter, 1, objects))
        return qMakePair(false, QStringLiteral("Не удалось завершить поиск. Ничего не удалено"));

    QVector<CK_OBJECT_HANDLE> certificates, others;
    for (CK_OBJECT_HANDLE object : objects) {
        CK_OBJECT_CLASS cls = 0;
        if (!readUlongAttr(fns, session, object, CKA_CLASS, cls))
            return qMakePair(false, QStringLiteral("Не удалось определить тип объекта. Ничего не удалено"));
        if (cls != CKO_CERTIFICATE) {
            if (withKeys)
                others.append(object);
        } else if (!certificateDer.isEmpty()) {
            const QByteArray der = readByteAttr(fns, session, object, CKA_VALUE);
            if (der.isEmpty())
                return qMakePair(false, QStringLiteral("Не удалось прочитать сертификат. Ничего не удалено"));
            if (der == certificateDer)
                certificates.append(object);
        }
    }
    if (!certificateDer.isEmpty() && certificates.isEmpty())
        return qMakePair(false, QStringLiteral("Выбранный сертификат не найден. Ничего не удалено"));

    // Если сертификат удалить нельзя, ключи должны остаться на месте.
    const QVector<CK_OBJECT_HANDLE> targets = certificates + others;
    if (targets.isEmpty())
        return qMakePair(false, QStringLiteral("Объекты не найдены"));
    int destroyed = 0;
    for (CK_OBJECT_HANDLE object : targets) {
        const CK_RV rv = fns->C_DestroyObject(session, object);
        if (rv != CKR_OK)
            return qMakePair(false, QStringLiteral("Удаление прервано. Удалено %1 из %2. %3")
                             .arg(destroyed).arg(targets.size()).arg(rvMessage(rv)));
        ++destroyed;
    }
    return qMakePair(true, QStringLiteral("Удалено объектов: %1").arg(destroyed));
}

} // namespace pkcs11
