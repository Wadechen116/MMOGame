#pragma once
#include <QTranslator>
#include <QHash>
#include <cstdint>
namespace mmo::qtclient {
// Installed before constructing the UI. The catalog is embedded, with no SDK
// translation tool or external file dependency in the packaged application.
class UiTranslator final : public QTranslator {
public:
    UiTranslator();
    bool isEmpty() const override { return strings_.isEmpty(); }
    QString translate(const char* context,const char* source,const char* disambiguation = nullptr,int n = -1) const override;
private:
    QHash<QByteArray,QString> strings_;
};
QString uiText(const char* source);
// Exact matches only: never reinterpret player chat or replace substrings in
// a server-provided character name, item name, or GM announcement.
QString serverUiText(const QString& source);
// Narrow authority contract: do not infer loot ownership from generic 403/409 or client-side timers.
bool isLootReservationError(uint32_t code,const QString& source);
QString serverErrorUiText(uint32_t code,const QString& source);
} // namespace mmo::qtclient
