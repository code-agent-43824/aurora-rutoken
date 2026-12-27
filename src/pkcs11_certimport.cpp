#include "pkcs11_certimport.h"
#include "der.h"
#include "pkcs11_errors.h"
#include "pkcs11_query.h"

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QFile>
#include <QtCore/QStringList>
#include <QtCore/QUrl>
#include <QtCore/QVector>
#include <QtNetwork/QSslCertificate>

namespace {

using asn1::CertFields;
using asn1::unwrapOctetString;

QByteArray stripLeadingZeros(QByteArray m)
{
    while (m.size() > 1 && static_cast<quint8>(m.at(0)) == 0x00)
        m.remove(0, 1);
    return m;
}

// RSA modulus из subjectPublicKey SEQUENCE { INTEGER modulus, INTEGER exponent }.
QByteArray rsaModulusFromSpk(const QByteArray &spk)
{
    const auto seq = asn1::readTlv(spk, 0);
    if (!seq.is(0x30))
        return QByteArray();
    const auto modInt = asn1::readTlv(spk, seq.contentPos, seq.end());
    if (!modInt.is(0x02))
        return QByteArray();
    return stripLeadingZeros(spk.mid(modInt.contentPos, modInt.len));
}

QByteArray reversedBytes(const QByteArray &a)
{
    QByteArray r(a.size(), '\0');
    for (int i = 0; i < a.size(); ++i)
        r[i] = a.at(a.size() - 1 - i);
    return r;
}

using pkcs11::readByteAttr;

// Ищем на токене открытый ключ, совпадающий с ключом сертификата; возвращаем его
// CKA_ID (пустой — если не найден). Для RSA сравниваем modulus; для ГОСТ —
// CKA_VALUE (распакованный) в прямом и обратном порядке байт (порядок координат
// у ГОСТ между сертификатом и токеном может различаться).
QByteArray matchKeyId(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE s, const CertFields &cf, QString &error)
{
    const QByteArray certGost = unwrapOctetString(cf.spkiPublicKey);
    const QByteArray certGostRev = reversedBytes(certGost);
    const QByteArray certRsaMod = rsaModulusFromSpk(cf.spkiPublicKey);

    QVector<CK_OBJECT_HANDLE> pubs;
    if (!pkcs11::findByClass(fns, s, CKO_PUBLIC_KEY, pubs)) {
        error = QStringLiteral("Не удалось проверить открытые ключи");
        return QByteArray();
    }
    for (int i = 0; i < pubs.size(); ++i) {
        const CK_OBJECT_HANDLE o = pubs.at(i);
        CK_ULONG kt = 0;
        CK_ATTRIBUTE a;
        a.type = CKA_KEY_TYPE;
        a.pValue = &kt;
        a.ulValueLen = sizeof(kt);
        const bool haveKt = (fns->C_GetAttributeValue(s, o, &a, 1) == CKR_OK && a.ulValueLen == sizeof(kt));

        if (haveKt && kt == CKK_RSA) {
            if (!certRsaMod.isEmpty()) {
                const QByteArray mod = stripLeadingZeros(readByteAttr(fns, s, o, CKA_MODULUS));
                if (!mod.isEmpty() && mod == certRsaMod)
                    return readByteAttr(fns, s, o, CKA_ID);
            }
        } else if (!certGost.isEmpty()) {
            const QByteArray val = unwrapOctetString(readByteAttr(fns, s, o, CKA_VALUE));
            if (!val.isEmpty() && (val == certGost || val == certGostRev))
                return readByteAttr(fns, s, o, CKA_ID);
        }
    }
    return QByteArray();
}

// Лежит ли на токене сертификат с точно такими байтами. Два одинаковых объекта —
// это один сертификат (docs/OBJECT_MODEL.md, раздел 2), поэтому копию не создаём.
bool certificateExists(CK_FUNCTION_LIST_PREFIX *fns, CK_SESSION_HANDLE s, const QByteArray &der,
                       QString &error)
{
    QVector<CK_OBJECT_HANDLE> certs;
    if (!pkcs11::findByClass(fns, s, CKO_CERTIFICATE, certs)) {
        error = QStringLiteral("Не удалось проверить список сертификатов");
        return false;
    }
    for (CK_OBJECT_HANDLE cert : certs) {
        const QByteArray value = readByteAttr(fns, s, cert, CKA_VALUE);
        if (value.isEmpty()) {
            error = QStringLiteral("Не удалось прочитать сертификат на устройстве");
            return false;
        }
        if (value == der)
            return true;
    }
    return false;
}

QByteArray readCertDer(const QString &filePath, QString &err)
{
    QString path = filePath;
    if (path.startsWith(QStringLiteral("file://")))
        path = QUrl(path).toLocalFile();

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        err = QStringLiteral("Не удалось открыть файл: ") + path;
        return QByteArray();
    }
    const QByteArray raw = file.readAll();
    file.close();
    if (raw.isEmpty()) {
        err = QStringLiteral("Файл пуст");
        return QByteArray();
    }

    const QByteArray beginMark = "-----BEGIN CERTIFICATE-----";
    const int b = raw.indexOf(beginMark);
    if (b >= 0) {
        const int e = raw.indexOf("-----END CERTIFICATE-----", b);
        if (e < 0) {
            err = QStringLiteral("Повреждённый PEM (нет END)");
            return QByteArray();
        }
        QByteArray body = raw.mid(b + beginMark.size(), e - (b + beginMark.size()));
        body.replace('\r', "").replace('\n', "").replace(' ', "").replace('\t', "");
        const QByteArray der = QByteArray::fromBase64(body);
        if (der.isEmpty()) {
            err = QStringLiteral("Не удалось декодировать PEM");
            return QByteArray();
        }
        return der;
    }
    return raw; // сырой DER
}

} // namespace

namespace pkcs11 {

ImportResult importCertificateFromFile(CK_FUNCTION_LIST_PREFIX *fns, unsigned long sessionHandle,
                                       const QString &filePath, const QString &label)
{
    ImportResult res;
    if (!fns || !fns->C_CreateObject) {
        res.message = QStringLiteral("Библиотека не предоставляет C_CreateObject");
        return res;
    }
    const CK_SESSION_HANDLE session = static_cast<CK_SESSION_HANDLE>(sessionHandle);

    QString err;
    const QByteArray der = readCertDer(filePath, err);
    if (der.isEmpty()) {
        res.message = err;
        return res;
    }

    CertFields cf;
    if (!asn1::parseCertFields(der, cf) || cf.subject.isEmpty()) {
        res.message = QStringLiteral("Файл не похож на X.509-сертификат");
        return res;
    }

    if (certificateExists(fns, session, der, res.message)) {
        res.message = QStringLiteral("Этот сертификат уже есть на Рутокене — копия не создана");
        return res;
    }

    if (!res.message.isEmpty())
        return res;

    // Метка: пользовательская → иначе Common Name из тела → иначе «imported».
    QByteArray labelBytes = label.toUtf8();
    if (labelBytes.isEmpty()) {
        const QSslCertificate qc(der, QSsl::Der);
        const QStringList cns = qc.isNull() ? QStringList()
                                            : qc.subjectInfo(QSslCertificate::CommonName);
        const QString cn = cns.isEmpty() ? QString() : cns.first();
        labelBytes = (cn.isEmpty() ? QStringLiteral("imported certificate") : cn).toUtf8();
    }

    // Приклеивание к паре по открытому ключу; иначе CKA_ID = SHA-1 от ключа.
    QByteArray id = matchKeyId(fns, session, cf, res.message);
    if (!res.message.isEmpty())
        return res;
    const bool attached = !id.isEmpty();
    if (id.isEmpty())
        id = QCryptographicHash::hash(unwrapOctetString(cf.spkiPublicKey), QCryptographicHash::Sha1);

    CK_OBJECT_CLASS cls = CKO_CERTIFICATE;
    CK_CERTIFICATE_TYPE ctype = CKC_X_509;
    CK_BBOOL yes = CK_TRUE_VALUE;
    CK_BBOOL no = 0;

    QVector<CK_ATTRIBUTE> tmpl;
    tmpl.reserve(10);
    const auto add = [&tmpl](CK_ATTRIBUTE_TYPE t, const void *v, CK_ULONG l) {
        CK_ATTRIBUTE a;
        a.type = t;
        a.pValue = const_cast<void *>(v);
        a.ulValueLen = l;
        tmpl.append(a);
    };
    add(CKA_CLASS, &cls, sizeof(cls));
    add(CKA_CERTIFICATE_TYPE, &ctype, sizeof(ctype));
    add(CKA_TOKEN, &yes, sizeof(yes));
    add(CKA_PRIVATE, &no, sizeof(no));
    add(CKA_VALUE, der.constData(), static_cast<CK_ULONG>(der.size()));
    add(CKA_SUBJECT, cf.subject.constData(), static_cast<CK_ULONG>(cf.subject.size()));
    if (!cf.issuer.isEmpty())
        add(CKA_ISSUER, cf.issuer.constData(), static_cast<CK_ULONG>(cf.issuer.size()));
    if (!cf.serial.isEmpty())
        add(CKA_SERIAL_NUMBER, cf.serial.constData(), static_cast<CK_ULONG>(cf.serial.size()));
    add(CKA_ID, id.constData(), static_cast<CK_ULONG>(id.size()));
    add(CKA_LABEL, labelBytes.constData(), static_cast<CK_ULONG>(labelBytes.size()));

    CK_OBJECT_HANDLE obj = 0;
    const CK_RV rv = fns->C_CreateObject(session, tmpl.data(),
                                         static_cast<CK_ULONG>(tmpl.size()), &obj);
    if (rv == CKR_OK) {
        res.ok = true;
        res.attached = attached;
        res.message = attached
                ? QStringLiteral("Сертификат импортирован и привязан к ключевой паре")
                : QStringLiteral("Сертификат импортирован (пара с таким открытым ключом не найдена)");
    } else {
        res.message = QStringLiteral("C_CreateObject: ") + pkcs11::rvMessage(rv);
    }
    return res;
}

} // namespace pkcs11
