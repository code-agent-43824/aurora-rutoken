#ifndef DER_H
#define DER_H

#include <QtCore/QByteArray>

namespace asn1 {

// Однобайтовые теги и определённая длина для полей сертификата и запроса.
struct Tlv {
    quint8 tag = 0;
    int contentPos = 0;
    int len = 0;
    bool ok = false;

    bool is(quint8 expected) const { return ok && tag == expected; }
    int end() const { return contentPos + len; }
};

Tlv readTlv(const QByteArray &data, int pos, int limit);

inline Tlv readTlv(const QByteArray &data, int pos)
{
    return readTlv(data, pos, data.size());
}

struct CertFields {
    QByteArray subject;
    QByteArray issuer;
    QByteArray serial;
    QByteArray spkiPublicKey; // содержимое subjectPublicKey BIT STRING без байта unused-bits
};

bool parseCertFields(const QByteArray &der, CertFields &out);
QByteArray unwrapOctetString(const QByteArray &data);

// Открытый ключ сертификата в нормализованном виде: содержимое subjectPublicKey
// без байта unused-bits, у ГОСТ дополнительно снята обёртка OCTET STRING. Тем же
// значением сертификат приклеивается к ключевой паре при импорте, поэтому по
// нему же ключевой контейнер связывается со своим сертификатом.
QByteArray publicKeyFromCertificate(const QByteArray &der);

} // namespace asn1

#endif // DER_H
