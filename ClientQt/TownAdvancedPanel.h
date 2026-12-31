#pragma once

#include <TownAdvancedWire.h>
#include <QWidget>
#include <QString>
#include <cstdint>
#include <functional>

class QComboBox;
class QLabel;
class QPushButton;
class QTableWidget;

namespace mmo::qtclient {

// Presentation of a host-validated advanced town session. Callbacks express
// intent only: no balance, vitals or owned companion is changed by this widget.
class TownAdvancedPanel final : public QWidget {
public:
    struct View {
        bool enabled = false,accepted = false,connected = false,inGame = false,alive = false;
        bool inRange = false,contextOpen = false,allowRosterActions = false,pending = false;
        bool walletKnown = false,catalogKnown = false,rosterKnown = false;
        std::uint32_t npcId = 0,services = 0;
        std::uint64_t contextId = 0;
        QString npcName,resultText;
        TownAdvancedWire::PetCatalog catalog;
        TownAdvancedWire::PetRoster roster;
        TownItemRules::CurrencyBalance wallet;
    };
    using RestoreHandler = std::function<void()>;
    using BuyHandler = std::function<void(std::uint32_t,CompanionEffects::Tenure,TownItemRules::Currency)>;
    using PetHandler = std::function<void(std::uint64_t)>;

    explicit TownAdvancedPanel(QWidget* parent = nullptr);
    bool setView(const View& view);
    const View& view() const { return view_; }
    void setRestoreHandler(RestoreHandler handler);
    void setBuyHandler(BuyHandler handler);
    void setSummonHandler(PetHandler handler);
    void setDismissHandler(PetHandler handler);

private:
    static bool validView(const View& view);
    bool ready() const;
    bool contextReady(std::uint32_t service) const;
    const TownAdvancedWire::CatalogEntry* selectedCatalog() const;
    const CompanionEffects::OwnedCompanion* selectedPet() const;
    CompanionEffects::Tenure selectedTenure() const;
    std::uint64_t selectedPrice() const;
    bool restoreAllowed() const;
    bool buyAllowed() const;
    bool summonAllowed() const;
    bool dismissAllowed() const;
    void renderView();
    void refreshAvailability();
    void requestRestore();
    void requestBuy();
    void requestSummon();
    void requestDismiss();

    View view_;
    RestoreHandler restoreHandler_;
    BuyHandler buyHandler_;
    PetHandler summonHandler_,dismissHandler_;
    QLabel *npc_ = nullptr,*wallet_ = nullptr,*price_ = nullptr,*status_ = nullptr;
    QTableWidget *catalog_ = nullptr,*roster_ = nullptr;
    QComboBox* tenure_ = nullptr;
    QPushButton *restore_ = nullptr,*buy_ = nullptr,*summon_ = nullptr,*dismiss_ = nullptr;
};

} // namespace mmo::qtclient
