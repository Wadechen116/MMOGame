#include "UiLocalization.h"
#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

static void initializeUiCatalog() { Q_INIT_RESOURCE(UiLocalization); }
namespace mmo::qtclient {
UiTranslator::UiTranslator()
{
    initializeUiCatalog();
    QFile file(QStringLiteral(":/ui/UiStrings_zh_TW.json"));
    if (!file.open(QIODevice::ReadOnly)) return;
    const auto catalog = QJsonDocument::fromJson(file.readAll()).object();
    for (auto it = catalog.begin(); it != catalog.end(); ++it)
        strings_.insert(it.key().toUtf8(),it.value().toString());
}
QString UiTranslator::translate(const char*,const char* source,const char*,int) const
{ return strings_.value(QByteArray(source)); }
QString uiText(const char* source) { return QCoreApplication::translate("MMOGameUI",source); }
QString serverUiText(const QString& source)
{ return uiText(source.toUtf8().constData()); }
} // namespace mmo::qtclient
