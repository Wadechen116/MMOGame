#pragma once

#include "WorldView.h"
#include "TownServicesPanel.h"
#include "TownAdvancedPanel.h"
#include <TownFeatureProfile.h>
#include <QMainWindow>
#include <array>

class QStackedWidget;
class QLineEdit;
class QSpinBox;
class QComboBox;
class QLabel;
class QPushButton;
class QPlainTextEdit;
class QProgressBar;
class QTableWidget;
class QDialog;

namespace mmo::qtclient {
class GameWindow : public QMainWindow {
public:
    explicit GameWindow(QWidget* parent = nullptr);
    explicit GameWindow(TownFeatureProfile::Profile profile,QWidget* parent = nullptr);
    explicit GameWindow(TownAdvancedProfile::Profile profile,QWidget* parent = nullptr);
    explicit GameWindow(EdinburghOutskirtsProfile::Profile profile,QWidget* parent = nullptr);
    ~GameWindow() override;
    GameSession& session() { return session_; }
    void setLoginRequest(const LoginRequest&);
    void startLogin(bool createAccount = false);
protected:
    bool eventFilter(QObject*,QEvent*) override;
private:
    void initializeWindow();
    void refreshAdvancedTown();
    QWidget* makeLogin();
    QWidget* makeGame();
    QWidget* makeChat();
    QWidget* makeInventory();
    QWidget* makeGuild();
    QWidget* makeParty();
    QWidget* makeRankings();
    void refresh(unsigned flags);
    void refreshDeath();
    void refreshCombatHud();
    void refreshTown();
    void makeTownDialog();
    void requireDestinationLogin();
    void refreshInventory();
    void refreshInventoryActions();
    void refreshGuild();
    void refreshParty();
    void refreshPartyInvite();
    void refreshPartyTargets();
    void refreshFollow();
    void refreshRankings();
    void sendChat();
    uint32_t selectedMember() const;
    uint32_t selectedPartyMember() const;
    uint32_t selectedItem() const;
    GameSession session_;
    TransportProfile transport_;
    bool adaptiveInterpolation_ = false,interpolateRemoteFacing_ = false;
    uint16_t partyVersion_ = 2;
    QStackedWidget* pages_ = nullptr;
    WorldView* world_ = nullptr;
    QWidget *gameplayActions_ = nullptr,*gameplayTabs_ = nullptr;
    QLineEdit *host_ = nullptr,*username_ = nullptr,*password_ = nullptr,*character_ = nullptr;
    QSpinBox* port_ = nullptr;
    QComboBox* characterClass_ = nullptr;
    QPushButton *login_ = nullptr,*register_ = nullptr;
    QLabel *loginStatus_ = nullptr,*error_ = nullptr,*identity_ = nullptr,*equipment_ = nullptr,*guildInfo_ = nullptr;
    QProgressBar *hp_ = nullptr,*mp_ = nullptr,*xp_ = nullptr;
    QLabel *targetName_ = nullptr,*targetDetails_ = nullptr,*worldSummary_ = nullptr;
    QProgressBar* targetHp_ = nullptr;
    std::array<QPushButton*,4> skillButtons_{};
    QPushButton *attack_ = nullptr,*pickup_ = nullptr;
    QWidget *chatPage_ = nullptr,*inventoryPage_ = nullptr,*guildPage_ = nullptr;
    QComboBox* chatChannel_ = nullptr;
    QLineEdit *chatText_ = nullptr,*recipient_ = nullptr,*guildName_ = nullptr,*guildId_ = nullptr;
    QPlainTextEdit* chat_ = nullptr;
    QPushButton *inventoryUse_ = nullptr,*inventoryEquip_ = nullptr;
    QLabel *inventoryActionStatus_ = nullptr,*equipmentStatsSummary_ = nullptr;
    QTableWidget *inventory_ = nullptr,*members_ = nullptr,*rankings_ = nullptr;
    QPushButton *promote_ = nullptr,*demote_ = nullptr,*transfer_ = nullptr;
    QWidget* partyPage_ = nullptr;
    QLabel *partyInfo_ = nullptr,*partyInviteInfo_ = nullptr;
    QTableWidget* partyMembers_ = nullptr;
    QComboBox* partyInviteTarget_ = nullptr;
    QPushButton *partyCreate_ = nullptr,*partyInvite_ = nullptr,*partyLeave_ = nullptr,*partyKick_ = nullptr,*partyDelegate_ = nullptr;
    QPushButton *partyAccept_ = nullptr,*partyDecline_ = nullptr,*partySync_ = nullptr;
    QPushButton *partyFollow_ = nullptr,*partyFollowStop_ = nullptr;
    QLabel* partyFollowStatus_ = nullptr;
    QLabel* partyLootInfo_ = nullptr;
    QComboBox* partyLootMode_ = nullptr;
    QPushButton* partyLootApply_ = nullptr;
    uint32_t shownPartyInvite_ = 0;
    QWidget* deathPanel_ = nullptr;
    QLabel* deathStatus_ = nullptr;
    QPushButton* respawn_ = nullptr;
    QDialog* townDialogWindow_ = nullptr;
    TownServicesPanel* townPanel_ = nullptr;
    TownAdvancedPanel* advancedTownPanel_ = nullptr;
    TownAdvancedPanel* advancedPetPanel_ = nullptr;
    QTableWidget* townEquipmentTable_ = nullptr;
    QLabel* townServiceInfo_ = nullptr;
    bool refreshingTown_ = false;
    bool wasInGame_ = false;
    bool destinationLoginRequired_ = false;
};
} // namespace mmo::qtclient
