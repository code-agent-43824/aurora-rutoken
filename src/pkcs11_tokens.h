#ifndef PKCS11_TOKENS_H
#define PKCS11_TOKENS_H

#include <QtCore/QString>
#include <QtCore/QVariantList>

struct CK_FUNCTION_LIST_PREFIX;

namespace pkcs11 {

// Перечислить подключённые токены (слоты с присутствующим токеном) через уже
// полученную таблицу функций. Каждый элемент — QVariantMap с ключами:
// label, serial, model, manufacturer, connection ("USB"/"NFC"/""),
// slotName, slotId, firmware, hardware, flags, present.
// Модуль должен быть инициализирован (C_Initialize) вызывающей стороной.
// При успехе заменяет cards целиком и возвращает пустую строку. При сбое
// возвращает описание ошибки, не публикуя неполный список.
QString listConnectedTokens(CK_FUNCTION_LIST_PREFIX *functions, QVariantList &cards);

// Повторная сверка после открытия сессии, до передачи PIN.
bool matchesSerial(CK_FUNCTION_LIST_PREFIX *functions, unsigned long slotId, const QString &expected);

// Эвристика типа подключения по имени PC/SC-слота (ридера).
QString connectionType(const QString &slotName);

} // namespace pkcs11

#endif // PKCS11_TOKENS_H
