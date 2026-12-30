#pragma once

#include <CharacterClassMetadata.h>
#include <TownItemRules.h>
#include <QComboBox>
#include <QString>
#include <QVector>
#include <QWidget>
#include <array>
#include <cstdint>
#include <functional>

class QLabel;
class QPushButton;
class QSpinBox;
class QTableWidget;

namespace mmo::qtclient {

// This is a local presentation gate. The session must separately establish an
// exact accepted Town profile before enabling the fifth class or sending it.
class TownClassSelector final : public QComboBox {
public:
    explicit TownClassSelector(QWidget* parent = nullptr);
    void setTownAccepted(bool accepted);
    bool townAccepted() const { return townAccepted_; }
    bool selectClass(std::uint32_t rawClass);
    std::uint32_t selectedClass() const;
private:
    bool townAccepted_ = false;
};

class TownServicesPanel final : public QWidget {
public:
    static constexpr std::uint32_t ShopService = 1;
    static constexpr std::uint32_t KnownServices = 0x3f;
    static constexpr std::uint32_t MaximumNpcId = 65535;
    static constexpr std::uint32_t MaximumQuantity = 1000000;
    static constexpr std::size_t MaximumShopItems = 64;
    static constexpr std::size_t MaximumInventoryItems = 50;

    struct ShopItem {
        std::uint32_t itemId = 0;
        QString name;
        TownItemRules::ItemMetadata metadata;
        std::uint8_t currencies = 0; // bit0 Gold, bit1 Points; explicit catalog availability.
        std::uint64_t goldPrice = 0, pointsPrice = 0;
        std::uint32_t maximumQuantity = 1;
    };
    struct OwnedItem {
        std::uint32_t inventorySlot = 0;
        QString name;
        TownItemRules::ItemInstance instance;
        TownItemRules::ItemMetadata metadata;
        std::uint8_t currencies = 0;
        std::uint64_t goldPrice = 0, pointsPrice = 0;
    };
    struct View {
        std::uint64_t requestContext = 0, revision = 0;
        std::uint32_t npcId = 0, shopId = 0, services = 0;
        QString npcName;
        std::uint32_t characterClass = 0;
        std::uint16_t level = 1;
        TownItemRules::CurrencyBalance wallet;
        QVector<ShopItem> shop;
        QVector<OwnedItem> inventory;
        TownItemRules::Equipment equipment{};
        std::array<TownItemRules::ItemMetadata, TownItemRules::kStorageSlots> equipmentMetadata{};
        std::array<QString, TownItemRules::kStorageSlots> equipmentNames{};
    };
    struct Request {
        std::uint64_t requestContext = 0, revision = 0, instanceUid = 0;
        std::uint32_t npcId = 0, shopId = 0, itemId = 0, inventorySlot = 0, quantity = 0;
        TownItemRules::Currency currency = TownItemRules::Currency::Gold;
    };
    using Handler = std::function<void(const Request&)>;

    explicit TownServicesPanel(QWidget* parent = nullptr);
    void setTownAccepted(bool accepted);
    void setConnected(bool connected);
    void setBuyHandler(Handler handler);
    void setSellHandler(Handler handler);
    // The caller supplies an authoritative, already-routed view. Invalid data
    // leaves the previous view intact; this widget grants no server authority.
    bool applyAuthoritativeView(const View& view);
    void closeDialog();
    bool hasAuthoritativeView() const { return haveView_; }
    const View& authoritativeView() const { return view_; }

private:
    static bool validView(const View& view);
    static bool validName(const QString& value);
    static bool validPrices(std::uint8_t currencies, std::uint64_t gold, std::uint64_t points);
    static bool totalPrice(std::uint64_t unit, std::uint32_t quantity, std::uint64_t& total);
    bool contextActive() const;
    bool buyAllowed() const;
    bool sellAllowed() const;
    void clearView();
    void renderView();
    void refreshAvailability();
    void requestBuy();
    void requestSell();
    TownItemRules::Currency selectedCurrency() const;

    bool townAccepted_ = false, connected_ = false, haveView_ = false;
    View view_;
    Handler buyHandler_, sellHandler_;
    QLabel *gold_ = nullptr, *points_ = nullptr, *npc_ = nullptr, *status_ = nullptr;
    QTableWidget *shop_ = nullptr, *inventory_ = nullptr, *equipment_ = nullptr;
    QSpinBox *buyQuantity_ = nullptr, *sellQuantity_ = nullptr;
    QComboBox* currency_ = nullptr;
    QPushButton *buy_ = nullptr, *sell_ = nullptr;
};
} // namespace mmo::qtclient
