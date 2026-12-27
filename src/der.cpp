#include "der.h"

namespace asn1 {

Tlv readTlv(const QByteArray &data, int pos, int limit)
{
    if (pos < 0 || limit < 2 || limit > data.size() || pos > limit - 2)
        return {};
    Tlv t;
    t.tag = static_cast<quint8>(data.at(pos++));
    quint32 length = static_cast<quint8>(data.at(pos++));
    if (length & 0x80U) {
        const int count = static_cast<int>(length & 0x7fU);
        if (!count || count > 4 || count > limit - pos)
            return {};
        length = 0;
        for (int i = 0; i < count; ++i)
            length = (length << 8) | static_cast<quint8>(data.at(pos++));
    }
    // До приведения к int и сложения сравниваем с остатком родительского поля.
    if (length > static_cast<quint32>(limit - pos))
        return {};
    t.contentPos = pos;
    t.len = static_cast<int>(length);
    t.ok = true;
    return t;
}

// Логика проверена на реальном сертификате (сверка смещений и RSA-modulus с
// openssl asn1parse): serial/issuer/subject/SubjectPublicKeyInfo извлекаются
// точно. Раскладка TBSCertificate одинакова для ГОСТ и RSA; различается только
// нормализация самого открытого ключа (ниже).
bool parseCertFields(const QByteArray &der, CertFields &out)
{
    out = CertFields();

    Tlv cert = readTlv(der, 0);
    if (!cert.is(0x30))
        return false; // Certificate SEQUENCE
    Tlv tbs = readTlv(der, cert.contentPos, cert.end());
    if (!tbs.is(0x30))
        return false; // TBSCertificate SEQUENCE

    int p = tbs.contentPos;
    Tlv f = readTlv(der, p, tbs.end());
    if (!f.ok)
        return false;
    if (f.tag == 0xA0) { // необязательный version [0]
        p = f.end();
        f = readTlv(der, p, tbs.end());
        if (!f.ok)
            return false;
    }
    if (f.tag != 0x02)
        return false; // serialNumber INTEGER
    out.serial = der.mid(p, f.end() - p);
    p = f.end();

    f = readTlv(der, p, tbs.end());
    if (!f.is(0x30))
        return false; // signature AlgorithmIdentifier (пропускаем)
    p = f.end();

    f = readTlv(der, p, tbs.end());
    if (!f.is(0x30))
        return false; // issuer Name
    out.issuer = der.mid(p, f.end() - p);
    p = f.end();

    f = readTlv(der, p, tbs.end());
    if (!f.is(0x30))
        return false; // validity (пропускаем)
    p = f.end();

    f = readTlv(der, p, tbs.end());
    if (!f.is(0x30))
        return false; // subject Name
    out.subject = der.mid(p, f.end() - p);
    p = f.end();

    Tlv spki = readTlv(der, p, tbs.end());
    if (!spki.is(0x30))
        return false; // SubjectPublicKeyInfo
    Tlv alg = readTlv(der, spki.contentPos, spki.end());
    if (!alg.is(0x30))
        return false; // algorithm
    Tlv bits = readTlv(der, alg.end(), spki.end());
    if (!bits.is(0x03) || bits.len < 1)
        return false; // subjectPublicKey BIT STRING
    out.spkiPublicKey = der.mid(bits.contentPos + 1, bits.len - 1); // без байта unused-bits

    return true;
}

// Если байты — единственный DER OCTET STRING, вернуть его содержимое; иначе как есть.
QByteArray unwrapOctetString(const QByteArray &d)
{
    Tlv t = readTlv(d, 0);
    if (t.is(0x04) && t.end() == d.size())
        return d.mid(t.contentPos, t.len);
    return d;
}

QByteArray publicKeyFromCertificate(const QByteArray &der)
{
    CertFields fields;
    if (!parseCertFields(der, fields) || fields.spkiPublicKey.isEmpty())
        return QByteArray();
    return unwrapOctetString(fields.spkiPublicKey);
}

} // namespace asn1
