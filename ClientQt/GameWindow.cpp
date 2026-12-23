#include "GameWindow.h"
#include "UiLocalization.h"
#include <PartyRules.h>
#include <UnsignedRatioRules.h>

#include <QComboBox>
#include <QApplication>
#include <QAbstractSpinBox>
#include <QAbstractItemView>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QStackedWidget>
#include <QTableWidget>
#include <QTextEdit>
#include <QTabWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <climits>
#include <cmath>

namespace mmo::qtclient {
namespace {
QPushButton* button(const QString& label,QWidget* parent) { auto* result = new QPushButton(label,parent); result->setMinimumHeight(32); return result; }
QTableWidget* table(const QStringList& labels,QWidget* parent)
{
    auto* result = new QTableWidget(0,int(labels.size()),parent); result->setHorizontalHeaderLabels(labels);
    result->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    result->verticalHeader()->hide(); result->setSelectionBehavior(QAbstractItemView::SelectRows);
    result->setSelectionMode(QAbstractItemView::SingleSelection); result->setEditTriggers(QAbstractItemView::NoEditTriggers);
    result->setAlternatingRowColors(true); return result;
}
template<class Widget> void setTextIfChanged(Widget* widget,const QString& text)
{ if (widget->text() != text) widget->setText(text); }
void setToolTipIfChanged(QWidget* widget,const QString& text)
{ if (widget->toolTip() != text) widget->setToolTip(text); }
QString className(unsigned index)
{ return QStringList{uiText("Warrior"),uiText("Mage"),uiText("Archer"),uiText("Assassin")}.value(int(index)); }
QString rankName(unsigned rank)
{ return QStringList{uiText("Member"),uiText("Officer"),uiText("Vice leader"),uiText("Guild leader")}.value(int(rank)); }
QString skillName(unsigned characterClass,unsigned slot)
{
    // Presentation names only; the session keeps the existing authoritative
    // class/slot action mapping. No guessed cooldown or MP balance is shown.
    static const char* names[][4] = {
        {"Slash","Whirlwind","War Cry","Execute"},
        {"Fireball","Ice Storm","Heal","Meteor"},
        {"Arrow Shot","Multi Shot","Eagle Eye","Rain of Arrows"},
        {"Backstab","Shadow Step","Poison Blade","Death Mark"}
    };
    return characterClass < 4 && slot < 4 ? uiText(names[characterClass][slot]) : QString();
}
QString targetName(uint8_t type)
{
    return QStringList{uiText("Slime"),uiText("Goblin"),uiText("Skeleton"),
        uiText("Orc"),uiText("Demon"),uiText("Dragon"),uiText("Boss")}.value(type,uiText("Monster"));
}
}
GameWindow::GameWindow(QWidget* parent) : QMainWindow(parent)
{
    setWindowTitle(QStringLiteral("MMOGame")); resize(1280,820); setMinimumSize(980,680);
    setStyleSheet(QStringLiteral(
        "QWidget{background:#14242c;color:#dfe9e8;font-size:13px;}"
        "QLineEdit,QSpinBox,QComboBox{background:#21343e;border:1px solid #38505a;border-radius:5px;padding:7px;}"
        "QLineEdit:focus,QSpinBox:focus{border:1px solid #73b9c1;}"
        "QPushButton{background:#29434e;border:1px solid #3b5b66;border-radius:5px;padding:5px 10px;}"
        "QPushButton:hover{background:#365966;}QPushButton:disabled{color:#71858d;background:#1c3039;}"
        "QPushButton#loginButton{background:#4a929b;color:#fff;border:none;font-weight:600;}"
        "QGroupBox{border:1px solid #304952;border-radius:8px;margin-top:12px;padding:14px;}"
        "QGroupBox::title{subcontrol-origin:margin;left:14px;padding:0 5px;}"
        "QPlainTextEdit,QTableWidget{background:#182b34;alternate-background-color:#1c3039;border:1px solid #304952;gridline-color:#2c444e;}"
        "QHeaderView::section{background:#243b45;color:#a9c6cb;padding:7px;border:none;}"
        "QTabWidget::pane{border:1px solid #304952;}QTabBar::tab{background:#1b303a;padding:10px 13px;}"
        "QTabBar::tab:selected{background:#2c4b57;color:#e8f6f5;}"
        "QProgressBar{background:#23363e;border:none;border-radius:4px;text-align:center;min-height:16px;font-size:11px;}"
        "QProgressBar::chunk{background:#66a995;border-radius:4px;}"
        "QProgressBar#mana::chunk{background:#5c91b2;}QProgressBar#experience::chunk{background:#ac9760;}"
        "QFrame#heroCard,QFrame#targetCard{background:#192e39;border:1px solid #3a5662;border-radius:9px;}"
        "QFrame#combatDock{background:#10212b;border:1px solid #3a5662;border-radius:10px;}"
        "QFrame#heroCard QLabel,QFrame#targetCard QLabel,QFrame#combatDock QLabel,QWidget#heroBars{background:transparent;}"
        "QLabel#targetName{font-size:15px;font-weight:600;color:#efc5a3;}"
        "QProgressBar#targetHealth::chunk{background:#cc8979;}"
        "QPushButton[combat=true]{background:#243d4b;border:1px solid #54717c;border-radius:8px;font-weight:600;}"
        "QPushButton[combat=true]:hover{background:#365765;border-color:#92c9c5;}"
        "QPushButton[combat=true]:pressed{background:#1b313d;border-color:#d9c58c;}"
        "QPushButton[combat=true]:disabled{color:#647985;background:#142732;border-color:#2b424e;}"
        "QStatusBar{background:#102028;color:#94b1b9;}"));
    pages_ = new QStackedWidget(this); pages_->addWidget(makeLogin()); pages_->addWidget(makeGame()); setCentralWidget(pages_);
    session_.changed = [this](unsigned flags) { refresh(flags); };
    session_.chatAdded = [this](const QString& message) { chat_->appendPlainText(message); };
    session_.error = [this](const QString& message) { error_->setText(message); statusBar()->showMessage(message,7000); };
    session_.loginRequired = [this] { requireDestinationLogin(); };
    session_.rewardAdded = [this](const QString& message) { statusBar()->showMessage(message,5000); };
    auto* deathTimer = new QTimer(this); deathTimer->setInterval(100);
    connect(deathTimer,&QTimer::timeout,this,[this] { refreshDeath(); refreshCombatHud(); }); deathTimer->start();
    auto* partyTimer = new QTimer(this); partyTimer->setInterval(250);
    connect(partyTimer,&QTimer::timeout,this,[this] { refreshPartyInvite(); refreshGuildInvite(); }); partyTimer->start();
    qApp->installEventFilter(this);
    refresh(GameSession::All);
}
GameWindow::~GameWindow()
{
    qApp->removeEventFilter(this);
    session_.changed = {}; session_.chatAdded = {}; session_.error = {}; session_.loginRequired = {};
}
QWidget* GameWindow::makeLogin()
{
    auto* page = new QWidget(this); auto* outer = new QVBoxLayout(page); outer->addStretch();
    auto* center = new QHBoxLayout; center->addStretch();
    auto* card = new QGroupBox(tr("Connect"),page); card->setMaximumWidth(470); card->setMinimumWidth(400);
    auto* layout = new QVBoxLayout(card);
    auto* title = new QLabel(QStringLiteral("MMOGame"),card); title->setStyleSheet(QStringLiteral("font-size:32px;font-weight:600;color:#e6f2ed;margin:8px 0;"));
    layout->addWidget(title); auto* description = new QLabel(tr("Enter the shared world."),card); description->setStyleSheet(QStringLiteral("color:#91aeb5;margin-bottom:12px;")); layout->addWidget(description);
    auto* form = new QFormLayout; form->setSpacing(12);
    auto* address = new QWidget(card); auto* addressLayout = new QHBoxLayout(address); addressLayout->setContentsMargins(0,0,0,0);
    host_ = new QLineEdit(QStringLiteral("127.0.0.1"),address); host_->setObjectName(QStringLiteral("serverHost"));
    port_ = new QSpinBox(address); port_->setRange(1,65535); port_->setValue(9000); port_->setObjectName(QStringLiteral("serverPort"));
    addressLayout->addWidget(host_,1); addressLayout->addWidget(port_); form->addRow(tr("Server"),address);
    username_ = new QLineEdit(card); username_->setMaxLength(31); username_->setObjectName(QStringLiteral("username")); form->addRow(tr("Account"),username_);
    password_ = new QLineEdit(card); password_->setEchoMode(QLineEdit::Password); password_->setMaxLength(31); password_->setObjectName(QStringLiteral("password")); form->addRow(tr("Password"),password_);
    character_ = new QLineEdit(card); character_->setMaxLength(15); character_->setObjectName(QStringLiteral("characterName")); form->addRow(tr("Character"),character_);
    characterClass_ = new QComboBox(card); characterClass_->addItems({tr("Warrior"),tr("Mage"),tr("Archer"),tr("Assassin")}); form->addRow(tr("Class for new character"),characterClass_);
    layout->addLayout(form);
    error_ = new QLabel(card); error_->setObjectName(QStringLiteral("loginError")); error_->setTextFormat(Qt::PlainText); error_->setWordWrap(true); error_->setStyleSheet(QStringLiteral("color:#e6aa96;")); layout->addWidget(error_);
    auto* actions = new QHBoxLayout;
    login_ = button(tr("Sign in"),card); login_->setObjectName(QStringLiteral("loginButton"));
    register_ = button(tr("Create account"),card); register_->setObjectName(QStringLiteral("registerButton"));
    actions->addWidget(login_,1); actions->addWidget(register_,1); layout->addLayout(actions);
    loginStatus_ = new QLabel(card); loginStatus_->setObjectName(QStringLiteral("loginStatus"));
    loginStatus_->setStyleSheet(QStringLiteral("color:#91aeb5;")); layout->addWidget(loginStatus_);
    connect(login_,&QPushButton::clicked,this,[this] { startLogin(false); });
    connect(register_,&QPushButton::clicked,this,[this] { startLogin(true); });
    connect(password_,&QLineEdit::returnPressed,login_,&QPushButton::click);
    center->addWidget(card); center->addStretch(); outer->addLayout(center); outer->addStretch(); return page;
}
QWidget* GameWindow::makeGame()
{
    auto* page = new QWidget(this); page->setObjectName(QStringLiteral("gamePage"));
    auto* layout = new QVBoxLayout(page); layout->setContentsMargins(12,10,12,8); layout->setSpacing(8);
    auto* header = new QHBoxLayout; header->setSpacing(12);
    auto* hero = new QFrame(page); hero->setObjectName(QStringLiteral("heroCard"));
    auto* heroLayout = new QHBoxLayout(hero); heroLayout->setContentsMargins(12,8,12,8);
    identity_ = new QLabel(hero); identity_->setObjectName(QStringLiteral("heroIdentity"));
    identity_->setStyleSheet(QStringLiteral("font-size:15px;font-weight:600;color:#d8eeeb;"));
    identity_->setMinimumWidth(155); heroLayout->addWidget(identity_);
    auto* bars = new QWidget(hero); bars->setObjectName(QStringLiteral("heroBars"));
    auto* barLayout = new QVBoxLayout(bars); barLayout->setContentsMargins(0,0,0,0); barLayout->setSpacing(3);
    hp_ = new QProgressBar(bars); mp_ = new QProgressBar(bars); xp_ = new QProgressBar(bars);
    hp_->setObjectName(QStringLiteral("health")); mp_->setObjectName(QStringLiteral("mana")); xp_->setObjectName(QStringLiteral("experience"));
    bars->setMinimumWidth(210); bars->setMaximumWidth(300);
    barLayout->addWidget(hp_); barLayout->addWidget(mp_); barLayout->addWidget(xp_); heroLayout->addWidget(bars,1); header->addWidget(hero,2);
    auto* target = new QFrame(page); target->setObjectName(QStringLiteral("targetCard")); target->setMinimumWidth(205);
    auto* targetLayout = new QVBoxLayout(target); targetLayout->setContentsMargins(12,7,12,7); targetLayout->setSpacing(3);
    targetName_ = new QLabel(target); targetName_->setObjectName(QStringLiteral("targetName"));
    targetHp_ = new QProgressBar(target); targetHp_->setObjectName(QStringLiteral("targetHealth"));
    targetDetails_ = new QLabel(target); targetDetails_->setObjectName(QStringLiteral("targetDetails"));
    targetDetails_->setStyleSheet(QStringLiteral("font-size:11px;color:#a2b6bc;"));
    targetLayout->addWidget(targetName_); targetLayout->addWidget(targetHp_); targetLayout->addWidget(targetDetails_); header->addWidget(target,1);
    worldSummary_ = new QLabel(page); worldSummary_->setObjectName(QStringLiteral("worldSummary"));
    worldSummary_->setAlignment(Qt::AlignRight|Qt::AlignVCenter); worldSummary_->setStyleSheet(QStringLiteral("color:#a3bec3;font-size:12px;"));
    header->addWidget(worldSummary_);
    auto* leave = button(tr("Log out"),page); connect(leave,&QPushButton::clicked,this,[this] { session_.logout(); }); header->addWidget(leave); layout->addLayout(header);
    deathPanel_ = new QWidget(page); deathPanel_->setObjectName(QStringLiteral("deathPanel"));
    auto* deathLayout = new QHBoxLayout(deathPanel_);
    deathStatus_ = new QLabel(deathPanel_); deathStatus_->setObjectName(QStringLiteral("deathStatus")); deathLayout->addWidget(deathStatus_,1);
    respawn_ = button(tr("Respawn"),deathPanel_); respawn_->setObjectName(QStringLiteral("respawnButton"));
    connect(respawn_,&QPushButton::clicked,this,[this] { session_.respawn(); }); deathLayout->addWidget(respawn_);
    layout->addWidget(deathPanel_);
    auto* split = new QSplitter(Qt::Horizontal,page); world_ = new WorldView(session_,split);
    auto* tabs = new QTabWidget(split); tabs->setMinimumWidth(330); gameplayTabs_ = tabs;
    tabs->setObjectName(QStringLiteral("gameTabs"));
    chatPage_ = makeChat(); chatPage_->setObjectName(QStringLiteral("chatPage")); tabs->addTab(chatPage_,tr("Chat"));
    partyPage_ = makeParty(); tabs->addTab(partyPage_,tr("Party · P"));
    inventoryPage_ = makeInventory(); inventoryPage_->setObjectName(QStringLiteral("inventoryPage")); tabs->addTab(inventoryPage_,tr("Bag · B"));
    guildPage_ = makeGuild(); guildPage_->setObjectName(QStringLiteral("guildPage")); tabs->addTab(guildPage_,tr("Guild · G")); tabs->addTab(makeRankings(),tr("Rankings"));
    split->addWidget(world_); split->addWidget(tabs); split->setStretchFactor(0,3); split->setStretchFactor(1,1); split->setSizes({900,360}); layout->addWidget(split,1);
    gameplayActions_ = new QFrame(page); gameplayActions_->setObjectName(QStringLiteral("combatDock"));
    auto* actions = new QHBoxLayout(gameplayActions_); actions->setContentsMargins(10,7,10,7); actions->setSpacing(8);
    auto* attack = button(tr("SPACE\nAttack"),gameplayActions_); attack_ = attack; attack->setObjectName(QStringLiteral("attackButton"));
    attack->setProperty("combat",true); attack->setFixedHeight(54); attack->setMinimumWidth(88);
    attack->setToolTip(tr("Select a monster, then hold Space or click Attack."));
    connect(attack,&QPushButton::clicked,world_,[this] { world_->attack(); world_->setFocus(); }); actions->addWidget(attack);
    auto* pickup = button(tr("E\nPick up"),gameplayActions_); pickup_ = pickup; pickup->setObjectName(QStringLiteral("pickupButton"));
    pickup->setProperty("combat",true); pickup->setFixedHeight(54); pickup->setMinimumWidth(88);
    pickup->setToolTip(tr("Pick up the nearest item within reach."));
    connect(pickup,&QPushButton::clicked,world_,[this] { world_->pickup(); world_->setFocus(); }); actions->addWidget(pickup);
    for (unsigned slot = 0; slot < 4; ++slot) {
        auto* skill = button(QString(),gameplayActions_); skillButtons_[slot] = skill;
        skill->setObjectName(QStringLiteral("skillButton%1").arg(slot+1)); skill->setProperty("combat",true);
        skill->setMinimumWidth(96); skill->setFixedHeight(54);
        connect(skill,&QPushButton::clicked,this,[this,slot] { world_->skill(slot); world_->setFocus(); }); actions->addWidget(skill);
    }
    actions->addStretch();
    auto* shortcuts = new QLabel(tr("B  Bag    P  Party    G  Guild\nEnter  Chat    Esc  Return to world"),gameplayActions_);
    shortcuts->setStyleSheet(QStringLiteral("color:#a5bec3;font-size:11px;")); actions->addWidget(shortcuts);
    layout->addWidget(gameplayActions_);
    auto* hint = new QLabel(tr("WASD / arrows  Move   ·   Hold left-click  Move   ·   R  Walk / Run   ·   Double-click monster / Space  Attack   ·   Right-drag  Camera   ·   Wheel  Zoom"),page);
    hint->setStyleSheet(QStringLiteral("color:#91aeb5;font-size:11px;")); hint->setWordWrap(true); layout->addWidget(hint); return page;
}
QWidget* GameWindow::makeChat()
{
    auto* page = new QWidget(this); auto* layout = new QVBoxLayout(page);
    chat_ = new QPlainTextEdit(page); chat_->setReadOnly(true); chat_->setMaximumBlockCount(400); chat_->setObjectName(QStringLiteral("chatHistory")); layout->addWidget(chat_,1);
    auto* channelRow = new QHBoxLayout; chatChannel_ = new QComboBox(page); chatChannel_->setObjectName(QStringLiteral("chatChannel"));
    chatChannel_->addItems({tr("Normal"),tr("Guild"),tr("Whisper"),tr("Party")});
    recipient_ = new QLineEdit(page); recipient_->setPlaceholderText(tr("Recipient name")); recipient_->setMaxLength(15); recipient_->hide(); channelRow->addWidget(chatChannel_); channelRow->addWidget(recipient_,1); layout->addLayout(channelRow);
    auto* inputRow = new QHBoxLayout; chatText_ = new QLineEdit(page); chatText_->setPlaceholderText(tr("Message")); chatText_->setMaxLength(512); chatText_->setObjectName(QStringLiteral("chatInput"));
    auto* send = button(tr("Send"),page); inputRow->addWidget(chatText_,1); inputRow->addWidget(send); layout->addLayout(inputRow);
    connect(chatChannel_,&QComboBox::currentIndexChanged,this,[this](int index) { recipient_->setVisible(index == 2); });
    connect(send,&QPushButton::clicked,this,[this] { sendChat(); }); connect(chatText_,&QLineEdit::returnPressed,this,[this] { sendChat(); }); return page;
}
QWidget* GameWindow::makeInventory()
{
    auto* page = new QWidget(this); auto* layout = new QVBoxLayout(page);
    equipment_ = new QLabel(page); equipment_->setWordWrap(true); equipment_->setStyleSheet(QStringLiteral("color:#a9c6cb;")); layout->addWidget(equipment_);
    inventory_ = table({tr("Slot"),tr("Item"),tr("Qty"),tr("Type")},page); layout->addWidget(inventory_,1);
    auto* actions = new QHBoxLayout; auto* use = button(tr("Use selected"),page); auto* equip = button(tr("Equip selected"),page);
    connect(use,&QPushButton::clicked,this,[this] { session_.useItem(selectedItem()); }); connect(equip,&QPushButton::clicked,this,[this] { session_.equipItem(selectedItem()); });
    actions->addWidget(use); actions->addWidget(equip); layout->addLayout(actions); return page;
}
QWidget* GameWindow::makeGuild()
{
    auto* page = new QWidget(this); auto* layout = new QVBoxLayout(page);
    guildInfo_ = new QLabel(page); guildInfo_->setWordWrap(true); layout->addWidget(guildInfo_);
    members_ = table({tr("Member"),tr("Rank")},page); members_->setObjectName(QStringLiteral("guildMembers")); layout->addWidget(members_,1);
    auto* admin = new QHBoxLayout; promote_ = button(tr("Promote"),page); demote_ = button(tr("Demote"),page); transfer_ = button(tr("Transfer leader"),page);
    kick_ = button(tr("Remove member"),page); kick_->setObjectName(QStringLiteral("guildKickButton"));
    connect(kick_,&QPushButton::clicked,this,[this] { session_.kickGuildMember(selectedMember()); });
    admin->addWidget(kick_); admin->addWidget(promote_); admin->addWidget(demote_); admin->addWidget(transfer_); layout->addLayout(admin);
    connect(promote_,&QPushButton::clicked,this,[this] { session_.setGuildRank(selectedMember(),1); });
    connect(demote_,&QPushButton::clicked,this,[this] { session_.setGuildRank(selectedMember(),0); });
    connect(transfer_,&QPushButton::clicked,this,[this] { session_.transferGuild(selectedMember()); });
    connect(members_,&QTableWidget::itemSelectionChanged,this,[this] {
        const bool allowed = session_.guild.leader == session_.sessionId && selectedMember() && selectedMember() != session_.sessionId;
        promote_->setEnabled(allowed); demote_->setEnabled(allowed); transfer_->setEnabled(allowed);
    kick_->setEnabled(session_.canKickGuildMember(selectedMember()));
    });
    auto* createRow = new QHBoxLayout; guildName_ = new QLineEdit(page); guildName_->setPlaceholderText(tr("New guild name")); guildName_->setMaxLength(31);
    auto* create = button(tr("Create"),page); createRow->addWidget(guildName_,1); createRow->addWidget(create); layout->addLayout(createRow);
    connect(create,&QPushButton::clicked,this,[this] { if (!session_.createGuild(guildName_->text().trimmed())) statusBar()->showMessage(tr("Enter a valid guild name."),5000); });
    auto* joinRow = new QHBoxLayout; guildId_ = new QLineEdit(page); guildId_->setPlaceholderText(tr("Guild ID")); guildId_->setMaximumWidth(110);
    auto* join = button(tr("Join"),page); auto* leave = button(tr("Leave"),page); joinRow->addWidget(guildId_); joinRow->addWidget(join); joinRow->addWidget(leave); layout->addLayout(joinRow);
    connect(join,&QPushButton::clicked,this,[this] { bool ok = false; const auto id = guildId_->text().toUInt(&ok); if (ok && id) session_.joinGuild(id); });
    connect(leave,&QPushButton::clicked,this,[this] { session_.leaveGuild(); });
    auto* inviteRow = new QHBoxLayout;
    guildInviteTarget_ = new QComboBox(page); guildInviteTarget_->setObjectName(QStringLiteral("guildInviteTarget"));
    guildInvite_ = button(tr("Invite to guild"),page); guildInvite_->setObjectName(QStringLiteral("guildInviteButton"));
    inviteRow->addWidget(guildInviteTarget_,1); inviteRow->addWidget(guildInvite_); layout->addLayout(inviteRow);
    connect(guildInviteTarget_,qOverload<int>(&QComboBox::currentIndexChanged),this,[this] {
        guildInvite_->setEnabled(session_.canInviteGuild(guildInviteTarget_->currentData().toUInt()));
    });
    connect(guildInvite_,&QPushButton::clicked,this,[this] { session_.inviteGuild(guildInviteTarget_->currentData().toUInt()); });
    guildInviteInfo_ = new QLabel(page); guildInviteInfo_->setWordWrap(true); guildInviteInfo_->setObjectName(QStringLiteral("guildInvitation")); layout->addWidget(guildInviteInfo_);
    auto* replyRow = new QHBoxLayout;
    guildAccept_ = button(tr("Accept"),page); guildAccept_->setObjectName(QStringLiteral("guildInviteAccept"));
    guildDecline_ = button(tr("Decline"),page); guildDecline_->setObjectName(QStringLiteral("guildInviteDecline"));
    replyRow->addWidget(guildAccept_); replyRow->addWidget(guildDecline_); layout->addLayout(replyRow);
    connect(guildAccept_,&QPushButton::clicked,this,[this] { session_.respondGuild(session_.guildInvitation.id,true); });
    connect(guildDecline_,&QPushButton::clicked,this,[this] { session_.respondGuild(session_.guildInvitation.id,false); });
    return page;
}
QWidget* GameWindow::makeParty()
{
    auto* page = new QWidget(this); page->setObjectName(QStringLiteral("partyPage")); auto* layout = new QVBoxLayout(page);
    partyInfo_ = new QLabel(page); partyInfo_->setObjectName(QStringLiteral("partyInfo")); partyInfo_->setWordWrap(true); layout->addWidget(partyInfo_);
    partyMembers_ = table({tr("Member"),tr("Role"),tr("HP"),tr("Shield")},page); partyMembers_->setObjectName(QStringLiteral("partyMembers")); layout->addWidget(partyMembers_,1);
    partyMembers_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    partyMembers_->horizontalHeader()->setSectionResizeMode(0,QHeaderView::Stretch);
    auto* follow = new QHBoxLayout;
    partyFollow_ = button(tr("Follow selected"),page); partyFollow_->setObjectName(QStringLiteral("partyFollow"));
    partyFollowStop_ = button(tr("Stop following"),page); partyFollowStop_->setObjectName(QStringLiteral("partyFollowStop"));
    follow->addWidget(partyFollow_); follow->addWidget(partyFollowStop_); layout->addLayout(follow);
    partyFollowStatus_ = new QLabel(page); partyFollowStatus_->setObjectName(QStringLiteral("partyFollowStatus"));
    partyFollowStatus_->setWordWrap(true); layout->addWidget(partyFollowStatus_);
    partyFollow_->setToolTip(tr("Follow a visible, living party member on this map. Moving or attacking stops following."));
    auto* admin = new QHBoxLayout;
    partyCreate_ = button(tr("Create"),page); partyCreate_->setObjectName(QStringLiteral("partyCreate"));
    partyLeave_ = button(tr("Leave"),page); partyLeave_->setObjectName(QStringLiteral("partyLeave"));
    partySync_ = button(tr("Refresh"),page); partySync_->setObjectName(QStringLiteral("partySync"));
    admin->addWidget(partyCreate_); admin->addWidget(partyLeave_); admin->addWidget(partySync_); layout->addLayout(admin);
    auto* leader = new QHBoxLayout;
    partyKick_ = button(tr("Kick selected"),page); partyKick_->setObjectName(QStringLiteral("partyKick"));
    partyDelegate_ = button(tr("Delegate leader"),page); partyDelegate_->setObjectName(QStringLiteral("partyDelegate"));
    leader->addWidget(partyKick_); leader->addWidget(partyDelegate_); layout->addLayout(leader);
    partyLootInfo_ = new QLabel(page); partyLootInfo_->setObjectName(QStringLiteral("partyLootInfo"));
    partyLootInfo_->setWordWrap(true); layout->addWidget(partyLootInfo_);
    auto* loot = new QHBoxLayout;
    partyLootMode_ = new QComboBox(page); partyLootMode_->setObjectName(QStringLiteral("partyLootMode"));
    partyLootMode_->addItem(tr("Basic"),uint8_t(PartyLootMode::Basic));
    partyLootMode_->addItem(tr("Sequential"),uint8_t(PartyLootMode::Sequential));
    partyLootMode_->addItem(tr("Random"),uint8_t(PartyLootMode::Random));
    partyLootMode_->setToolTip(tr("Choose how future loot is assigned. Only the party leader can change this."));
    partyLootApply_ = button(tr("Apply loot mode"),page); partyLootApply_->setObjectName(QStringLiteral("partyLootApply"));
    loot->addWidget(partyLootMode_,1); loot->addWidget(partyLootApply_); layout->addLayout(loot);
    auto* invite = new QHBoxLayout;
    partyInviteTarget_ = new QComboBox(page); partyInviteTarget_->setObjectName(QStringLiteral("partyInviteTarget"));
    partyInvite_ = button(tr("Invite"),page); partyInvite_->setObjectName(QStringLiteral("partyInvite"));
    invite->addWidget(partyInviteTarget_,1); invite->addWidget(partyInvite_); layout->addLayout(invite);
    partyInviteInfo_ = new QLabel(page); partyInviteInfo_->setObjectName(QStringLiteral("partyInvitation")); partyInviteInfo_->setWordWrap(true); layout->addWidget(partyInviteInfo_);
    auto* reply = new QHBoxLayout;
    partyAccept_ = button(tr("Accept"),page); partyAccept_->setObjectName(QStringLiteral("partyAccept"));
    partyDecline_ = button(tr("Decline"),page); partyDecline_->setObjectName(QStringLiteral("partyDecline"));
    reply->addWidget(partyAccept_); reply->addWidget(partyDecline_); layout->addLayout(reply);
    auto* scope = new QLabel(tr("Party chat: select Party or start a message with ;. Parties currently stay on this map."),page);
    scope->setWordWrap(true); layout->addWidget(scope);
    auto report = [this](bool sent) { if (!sent) statusBar()->showMessage(tr("Party action unavailable. Refresh the party and try again."),5000); };
    connect(partyCreate_,&QPushButton::clicked,this,[this,report] { report(session_.createParty()); });
    connect(partyLeave_,&QPushButton::clicked,this,[this,report] { report(session_.leaveParty()); });
    connect(partySync_,&QPushButton::clicked,this,[this,report] { report(session_.syncParty()); });
    connect(partyInvite_,&QPushButton::clicked,this,[this,report] { report(session_.inviteParty(partyInviteTarget_->currentData().toUInt())); });
    connect(partyKick_,&QPushButton::clicked,this,[this,report] { report(session_.kickParty(selectedPartyMember())); });
    connect(partyDelegate_,&QPushButton::clicked,this,[this,report] { report(session_.delegateParty(selectedPartyMember())); });
    connect(partyLootApply_,&QPushButton::clicked,this,[this,report] {
        report(session_.setPartyLootMode(uint8_t(partyLootMode_->currentData().toUInt())));
    });
    connect(partyLootMode_,&QComboBox::currentIndexChanged,this,[this] {
        partyLootApply_->setEnabled(session_.canSetPartyLootMode() &&
            partyLootMode_->currentData().toUInt() != session_.partyLootMode);
    });
    connect(partyAccept_,&QPushButton::clicked,this,[this,report] { report(session_.respondParty(true)); });
    connect(partyDecline_,&QPushButton::clicked,this,[this,report] { report(session_.respondParty(false)); });
    connect(partyFollow_,&QPushButton::clicked,this,[this] {
        world_->stopActions();
        if (!session_.followParty(selectedPartyMember()))
            statusBar()->showMessage(tr("Choose a visible, living party member on this map to follow."),5000);
        world_->setFocus();
    });
    connect(partyFollowStop_,&QPushButton::clicked,this,[this] { session_.stopFollowing(); });
    connect(partyMembers_,&QTableWidget::itemSelectionChanged,this,[this] {
        const bool enabled = session_.inGame && session_.partyReady && session_.party.leader == session_.sessionId &&
            selectedPartyMember() && selectedPartyMember() != session_.sessionId;
        partyKick_->setEnabled(enabled); partyDelegate_->setEnabled(enabled);
        refreshFollow();
    });
    return page;
}
QWidget* GameWindow::makeRankings()
{
    auto* page = new QWidget(this); auto* layout = new QVBoxLayout(page);
    rankings_ = table({tr("Player"),tr("Level"),tr("Guild"),tr("EXP")},page);
    rankings_->setObjectName(QStringLiteral("rankings")); layout->addWidget(rankings_,1);
    auto* refresh = button(tr("Refresh rankings"),page); connect(refresh,&QPushButton::clicked,this,[this] { session_.requestRankings(); }); layout->addWidget(refresh); return page;
}
void GameWindow::setLoginRequest(const LoginRequest& request)
{
    destinationLoginRequired_ = false;
    transport_ = request.transport;
    adaptiveInterpolation_ = request.adaptiveInterpolation;
    partyVersion_ = request.partyVersion;
    partyRewardFeedback_ = request.partyRewardFeedback;
    host_->setText(request.host); port_->setValue(request.port); username_->setText(request.username);
    password_->setText(request.password); character_->setText(request.character); characterClass_->setCurrentIndex(request.characterClass);
}
void GameWindow::startLogin(bool createAccount)
{
    LoginRequest request; request.host = host_->text(); request.port = quint16(port_->value());
    request.transport = transport_;
    request.adaptiveInterpolation = adaptiveInterpolation_;
    request.partyVersion = partyVersion_;
    request.partyRewardFeedback = partyRewardFeedback_;
    request.username = username_->text().trimmed(); request.password = password_->text(); request.character = character_->text().trimmed();
    request.characterClass = uint8_t(characterClass_->currentIndex()); request.createAccount = createAccount;
    error_->clear();
    // Preserve the destination reminder when validation fails locally.
    if (session_.login(request)) { destinationLoginRequired_ = false; chat_->clear(); refresh(GameSession::Connection); }
}
void GameWindow::requireDestinationLogin()
{
    const auto destination = session_.transportProfile();
    // Only logical routing changes. The user's Gateway and TLS trust settings
    // remain the connection authority; game packets never provide endpoints.
    transport_.routePreface = destination.routePreface;
    transport_.world = destination.world; transport_.map = destination.map; transport_.region = destination.region;
    destinationLoginRequired_ = true; password_->clear(); error_->clear();
    world_->stopActions(); refresh(GameSession::Connection); password_->setFocus();
}
void GameWindow::sendChat()
{
    auto channel = chatChannel_->currentIndex() == 1 ? ChatChannel::Guild : chatChannel_->currentIndex() == 2 ? ChatChannel::Whisper :
        chatChannel_->currentIndex() == 3 ? ChatChannel::Party : ChatChannel::Normal;
    auto message = chatText_->text();
    if (message.startsWith(QLatin1Char(';'))) { channel = ChatChannel::Party; message.remove(0,1); }
    if (session_.chat(channel,message,recipient_->text().trimmed())) chatText_->clear();
    else statusBar()->showMessage(tr("Message not sent. Check its length, recipient and channel."),6000);
}
uint32_t GameWindow::selectedItem() const
{
    const int row = inventory_->currentRow(); const auto* item = row >= 0 ? inventory_->item(row,0) : nullptr;
    if (!item) return 0;
    const auto slot = item->data(Qt::UserRole).toUInt(); return slot < session_.inventory.size() ? session_.inventory[slot].itemId : 0;
}
uint32_t GameWindow::selectedMember() const
{ const auto* item = members_->currentRow() >= 0 ? members_->item(members_->currentRow(),0) : nullptr; return item ? item->data(Qt::UserRole).toUInt() : 0; }
uint32_t GameWindow::selectedPartyMember() const
{ const auto* item = partyMembers_->currentRow() >= 0 ? partyMembers_->item(partyMembers_->currentRow(),0) : nullptr; return item ? item->data(Qt::UserRole).toUInt() : 0; }
bool GameWindow::eventFilter(QObject* watched,QEvent* event)
{
    if (event->type() == QEvent::KeyPress && session_.inGame && !session_.portalTransitionActive()) {
        auto* key = static_cast<QKeyEvent*>(event); auto* focus = QApplication::focusWidget();
        bool controlOwnsKeys = false;
        for (auto* control = focus; control && control != this; control = control->parentWidget())
            if (qobject_cast<QComboBox*>(control) || qobject_cast<QAbstractItemView*>(control) || qobject_cast<QAbstractSpinBox*>(control))
                controlOwnsKeys = true;
        const bool editing = controlOwnsKeys || qobject_cast<QLineEdit*>(focus) || qobject_cast<QTextEdit*>(focus) ||
            qobject_cast<QPlainTextEdit*>(focus) || qobject_cast<QAbstractSpinBox*>(focus);
        if (key->key() == Qt::Key_P && key->modifiers() == Qt::NoModifier && !editing &&
            focus && (focus == this || isAncestorOf(focus))) {
            if (!key->isAutoRepeat()) {
                world_->stopActions(); static_cast<QTabWidget*>(gameplayTabs_)->setCurrentWidget(partyPage_); partyMembers_->setFocus();
            }
            return true;
        }
        if (key->modifiers() == Qt::NoModifier && focus && (focus == this || isAncestorOf(focus))) {
            auto* tabs = static_cast<QTabWidget*>(gameplayTabs_);
            if (!editing && (key->key() == Qt::Key_B || key->key() == Qt::Key_I || key->key() == Qt::Key_G)) {
                if (!key->isAutoRepeat()) {
                    world_->stopActions();
                    tabs->setCurrentWidget(key->key() == Qt::Key_G ? guildPage_ : inventoryPage_);
                    (key->key() == Qt::Key_G ? static_cast<QWidget*>(guildName_) : static_cast<QWidget*>(inventory_))->setFocus();
                }
                return true;
            }
            if (!editing && (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter)) {
                if (!key->isAutoRepeat()) { world_->stopActions(); tabs->setCurrentWidget(chatPage_); chatText_->setFocus(); }
                return true;
            }
            if (key->key() == Qt::Key_Escape && !controlOwnsKeys) {
                if (!key->isAutoRepeat()) { world_->stopActions(); world_->setFocus(); }
                return true;
            }
        }
    }
    return QMainWindow::eventFilter(watched,event);
}
void GameWindow::refresh(unsigned flags)
{
    refreshDeath();
    if (flags & GameSession::Connection) {
        const bool transitioning = session_.portalTransitionActive();
        const auto status = destinationLoginRequired_ ? tr("Destination saved. Please sign in again.") : session_.status;
        pages_->setCurrentIndex(session_.inGame || transitioning ? 1 : 0); loginStatus_->setText(status);
        login_->setEnabled(!session_.busy && !transitioning); register_->setEnabled(!session_.busy && !transitioning); statusBar()->showMessage(status);
        world_->setEnabled(!transitioning); gameplayActions_->setEnabled(!transitioning); gameplayTabs_->setEnabled(!transitioning);
        if (transitioning) world_->stopActions();
        if (session_.inGame && !wasInGame_) { password_->clear(); world_->setFocus(); }
        wasInGame_ = session_.inGame;
    }
    if (flags & GameSession::Stats) {
        identity_->setText(tr("%1\nLv %2  %3").arg(session_.local.name).arg(session_.local.level).arg(className(session_.local.characterClass)));
        hp_->setRange(0,std::max(1,session_.local.maxHp)); hp_->setValue(session_.local.hp); hp_->setFormat(tr("HP %v / %m"));
        mp_->setRange(0,std::max(1,session_.local.maxMp)); mp_->setValue(session_.local.mp); mp_->setFormat(tr("MP %v / %m"));
        constexpr int xpSteps = 10000;
        const uint64_t boundedXp = std::min<uint64_t>(session_.exp,session_.requiredExp);
        // Exact even when the future EXP64 model would overflow XP*10000.
        // Clamp only the visual fill; preserve the displayed authority totals.
        const auto xpRatio = UnsignedRatioRules::Scale(boundedXp,session_.requiredExp,uint64_t(xpSteps));
        const int xpValue = xpRatio ? int(xpRatio.quotient) : 0;
        xp_->setRange(0,xpSteps); xp_->setValue(xpValue);
        xp_->setFormat(tr("EXP %1 / %2").arg(qulonglong(session_.exp)).arg(qulonglong(session_.requiredExp)));
    }
    if (flags & GameSession::Inventory) refreshInventory();
    if (flags & (GameSession::GuildChanged|GameSession::Stats|GameSession::Connection|GameSession::World)) refreshGuild();
    if (flags & (GameSession::PartyChanged|GameSession::Connection)) refreshParty();
    if (flags & (GameSession::FollowChanged|GameSession::World|GameSession::Stats|GameSession::Connection)) refreshFollow();
    if (flags & GameSession::Rankings) refreshRankings();
    if (flags & GameSession::World) { world_->update(); refreshPartyTargets(); }
    if (flags & (GameSession::World|GameSession::Stats|GameSession::Connection)) refreshCombatHud();
}
void GameWindow::refreshCombatHud()
{
    const bool playable = session_.inGame && !session_.isDead() && !session_.portalTransitionActive();
    gameplayActions_->setEnabled(playable);
    for (unsigned slot = 0; slot < skillButtons_.size(); ++slot) {
        const auto name = skillName(session_.local.characterClass,slot);
        setTextIfChanged(skillButtons_[slot],tr("%1\n%2").arg(slot+1).arg(name));
        setToolTipIfChanged(skillButtons_[slot],tr("%1 · Press %2. Select a monster for targeted skills.").arg(name).arg(slot+1));
    }
    setTextIfChanged(worldSummary_,tr("Map %1\nNearby players: %2").arg(session_.mapId).arg(session_.inGame ? session_.players.size()+1 : 0));
    const auto target = session_.monsters.constFind(world_->selectedMonster());
    const bool known = session_.inGame && target != session_.monsters.cend();
    attack_->setEnabled(playable && known && target->hp > 0);
    bool nearbyItem = false;
    for (const auto& item : session_.items) {
        const auto delta = item.position-session_.local.position;
        if (std::hypot(delta.x(),delta.y()) <= ATTACK_RANGE) { nearbyItem = true; break; }
    }
    pickup_->setEnabled(playable && nearbyItem);
    targetHp_->setVisible(known);
    if (!known) {
        setTextIfChanged(targetName_,tr("Choose a target")); setTextIfChanged(targetDetails_,tr("Click a monster in the world."));
        return;
    }
    setTextIfChanged(targetName_,tr("%1 · Lv %2").arg(targetName(target->type)).arg(target->level));
    const int maximum = std::max(1,target->maxHp);
    if (targetHp_->minimum() != 0 || targetHp_->maximum() != maximum) targetHp_->setRange(0,maximum);
    const int hp = std::clamp(target->hp,0,maximum);
    if (targetHp_->value() != hp) targetHp_->setValue(hp);
    const auto format = target->maxHp > 0 ? tr("HP %v / %m") : tr("HP %1 / Unknown").arg(std::max(0,target->hp));
    if (targetHp_->format() != format) targetHp_->setFormat(format);
    const auto delta = target->position-session_.local.position;
    setTextIfChanged(targetDetails_,tr("%1 tiles away · Space to attack").arg(std::hypot(delta.x(),delta.y()),0,'f',1));
}
void GameWindow::refreshDeath()
{
    const bool dead = session_.isDead(); deathPanel_->setVisible(dead);
    if (dead) world_->stopActions();
    const int delay = session_.respawnDelayMs();
    respawn_->setEnabled(dead && !session_.respawnPending && !delay && !session_.portalTransitionActive());
    setTextIfChanged(deathStatus_,session_.respawnPending ? tr("Waiting for respawn…") :
        delay ? tr("You have fallen. Respawn available in %1 s.").arg((delay+999)/1000) : tr("You have fallen. Ready to respawn."));
}
void GameWindow::refreshInventory()
{
    // The session already contains the incoming snapshot. Keep the displayed
    // slot/item pair, rather than reading its possibly replaced session item.
    const auto* current = inventory_->currentRow() >= 0 ? inventory_->item(inventory_->currentRow(),0) : nullptr;
    const int selectedSlot = current ? current->data(Qt::UserRole).toInt() : -1;
    const uint32_t selectedId = current ? current->data(Qt::UserRole+1).toUInt() : 0;
    inventory_->setRowCount(0);
    const QStringList types{tr("Weapon"),tr("Armor"),tr("Helmet"),tr("Shield"),tr("Potion"),tr("Scroll"),tr("Material")};
    for (size_t slot = 0; slot < session_.inventory.size(); ++slot) {
        const auto& item = session_.inventory[slot]; if (!item.itemId || !item.quantity) continue;
        const int row = inventory_->rowCount(); inventory_->insertRow(row);
        auto* index = new QTableWidgetItem(QString::number(slot+1)); index->setData(Qt::UserRole,uint(slot)); index->setData(Qt::UserRole+1,item.itemId); inventory_->setItem(row,0,index);
        inventory_->setItem(row,1,new QTableWidgetItem(item.name)); inventory_->setItem(row,2,new QTableWidgetItem(QString::number(item.quantity)));
        inventory_->setItem(row,3,new QTableWidgetItem(types.value(item.type)));
        if (int(slot) == selectedSlot && item.itemId == selectedId) inventory_->setCurrentCell(row,0);
    }
    QStringList equipment; for (const auto& item : session_.equipment) if (item.itemId) equipment.push_back(item.name);
    equipment_->setText(equipment.isEmpty() ? tr("No equipment") : tr("Equipped: %1").arg(equipment.join(QStringLiteral(", "))));
}
void GameWindow::refreshGuild()
{
    const uint32_t selected = selectedMember(); members_->setRowCount(0);
    guildInfo_->setText(session_.guild.id ? tr("%1 · %2/%3 members\nLeader: %4 · Guild ID: %5").arg(session_.guild.name).arg(session_.guild.count).arg(session_.guild.maximum).arg(session_.guild.leaderName).arg(session_.guild.id) : tr("Not in a guild"));
    auto members = session_.guild.members.values(); std::sort(members.begin(),members.end(),[](const GuildMember& a,const GuildMember& b) { return a.rank != b.rank ? a.rank > b.rank : a.name < b.name; });
    for (const auto& member : members) {
        const int row = members_->rowCount(); members_->insertRow(row);
        auto* name = new QTableWidgetItem(member.name); name->setData(Qt::UserRole,member.id); members_->setItem(row,0,name); members_->setItem(row,1,new QTableWidgetItem(rankName(member.rank)));
        if (member.id == selected) members_->setCurrentCell(row,0);
    }
    const bool allowed = session_.guild.leader == session_.sessionId && selectedMember() && selectedMember() != session_.sessionId;
    promote_->setEnabled(allowed); demote_->setEnabled(allowed); transfer_->setEnabled(allowed);
    kick_->setEnabled(session_.canKickGuildMember(selectedMember()));
    const auto selectedTarget = guildInviteTarget_->currentData().toUInt();
    const QSignalBlocker blocker(guildInviteTarget_);
    guildInviteTarget_->clear();
    auto targets = session_.players.values();
    std::sort(targets.begin(),targets.end(),[](const Player& a,const Player& b) { return a.name < b.name; });
    for (const auto& player : targets) if (player.id != session_.sessionId && !player.guildId) guildInviteTarget_->addItem(player.name,player.id);
    const auto index = guildInviteTarget_->findData(selectedTarget); if (index >= 0) guildInviteTarget_->setCurrentIndex(index);
    guildInvite_->setEnabled(session_.canInviteGuild(guildInviteTarget_->currentData().toUInt()));
    refreshGuildInvite();
}
void GameWindow::refreshGuildInvite()
{
    const auto remaining = session_.guildInviteRemainingMs();
    const bool enabled = session_.inGame && !session_.isDead() && session_.guildInviteReady && remaining &&
        !session_.guildResponding && !session_.guild.id && !session_.portalTransitionActive();
    guildAccept_->setEnabled(enabled); guildDecline_->setEnabled(enabled);
    guildInviteInfo_->setText(remaining ? tr("%1 invited you to guild %2 · %3 s%4").arg(session_.guildInvitation.inviterName)
        .arg(session_.guildInvitation.guildName).arg((remaining+999)/1000).arg(session_.guildResponding ? tr(" · Waiting for response…") : QString{}) : tr("No pending invitation"));
    if (guildInviteDialog_ && (!enabled || shownGuildInvite_ != session_.guildInvitation.id || shownGuildGeneration_ != session_.guildInviteGeneration())) {
        auto* old = guildInviteDialog_.data(); guildInviteDialog_ = nullptr;
        old->disconnect(this); old->reject(); old->deleteLater();
    }
    if (!remaining) { shownGuildInvite_ = 0; return; }
    if (!enabled || (shownGuildInvite_ == session_.guildInvitation.id && shownGuildGeneration_ == session_.guildInviteGeneration())) return;
    shownGuildInvite_ = session_.guildInvitation.id; shownGuildGeneration_ = session_.guildInviteGeneration();
    const auto id = shownGuildInvite_; const auto generation = shownGuildGeneration_;
    auto* box = new QMessageBox(QMessageBox::Question,tr("Guild invitation"),
        tr("%1 invited you to guild %2. Accept?").arg(session_.guildInvitation.inviterName).arg(session_.guildInvitation.guildName),
        QMessageBox::Yes|QMessageBox::No,this);
    box->setObjectName(QStringLiteral("guildInviteDialog")); box->setTextFormat(Qt::PlainText);
    box->button(QMessageBox::Yes)->setText(tr("Accept")); box->button(QMessageBox::No)->setText(tr("Decline"));
    box->setDefaultButton(QMessageBox::No); box->setAttribute(Qt::WA_DeleteOnClose);
    guildInviteDialog_ = box;
    connect(box,&QMessageBox::finished,this,[this,id,generation](int result) {
        if (session_.guildInviteGeneration() == generation && session_.guildInvitation.id == id)
            session_.respondGuild(id,result == QMessageBox::Yes);
    });
    box->setWindowModality(Qt::NonModal); box->show();
}
void GameWindow::refreshPartyTargets()
{
    const auto selected = partyInviteTarget_->currentData().toUInt();
    partyInviteTarget_->clear();
    auto players = session_.players.values();
    std::sort(players.begin(),players.end(),[](const Player& a,const Player& b) { return a.name < b.name; });
    for (const auto& player : players) {
        if (!player.id || player.id == session_.sessionId) continue;
        const bool member = std::any_of(session_.party.members.cbegin(),session_.party.members.cend(),
            [&player](const PartyMemberView& entry) { return entry.alias == player.id; });
        if (!member) partyInviteTarget_->addItem(player.name,player.id);
    }
    const int index = partyInviteTarget_->findData(selected); if (index >= 0) partyInviteTarget_->setCurrentIndex(index);
    const bool allowed = session_.inGame && session_.partyReady &&
        (!session_.party.id || (session_.party.leader == session_.sessionId && session_.party.members.size() < session_.partyMaximum));
    partyInviteTarget_->setEnabled(allowed); partyInvite_->setEnabled(allowed && partyInviteTarget_->count() > 0);
}
void GameWindow::refreshFollow()
{
    partyFollow_->setEnabled(session_.canFollowParty(selectedPartyMember()));
    partyFollowStop_->setEnabled(session_.followTarget() != 0);
    partyFollowStatus_->setText(session_.followStatus().isEmpty() ? tr("Not following") : session_.followStatus());
}
void GameWindow::refreshPartyInvite()
{
    const auto remaining = session_.partyInviteRemainingMs();
    const bool enabled = session_.inGame && session_.partyReady && remaining && !session_.partyResponding;
    partyAccept_->setEnabled(enabled); partyDecline_->setEnabled(enabled);
    partyInviteInfo_->setText(remaining ? tr("%1 invited you to a party · %2 s%3").arg(session_.partyInvitation.name)
        .arg((remaining+999)/1000).arg(session_.partyResponding ? tr(" · Waiting for response…") : QString{}) : tr("No pending invitation"));
    auto* tabs = static_cast<QTabWidget*>(gameplayTabs_);
    tabs->setTabText(tabs->indexOf(partyPage_),remaining ? tr("Party · P (1)") : tr("Party · P"));
    if (remaining && shownPartyInvite_ != session_.partyInvitation.id) {
        shownPartyInvite_ = session_.partyInvitation.id;
        statusBar()->showMessage(tr("%1 invited you to a party. Open Party (P) to accept or decline.").arg(session_.partyInvitation.name),10000);
    } else if (!remaining) shownPartyInvite_ = 0;
}
void GameWindow::refreshParty()
{
    const auto selected = selectedPartyMember(); partyMembers_->setRowCount(0);
    partyInfo_->setText(!session_.partyReady ? tr("Party is unavailable on this connection.") : session_.party.id ?
        tr("Party · %1/%2 members").arg(session_.party.members.size()).arg(session_.partyMaximum) : tr("Not in a party · Up to %1 members").arg(session_.partyMaximum));
    for (const auto& member : session_.party.members) {
        const int row = partyMembers_->rowCount(); partyMembers_->insertRow(row);
        auto* name = new QTableWidgetItem(member.name); name->setData(Qt::UserRole,member.alias); partyMembers_->setItem(row,0,name);
        partyMembers_->setItem(row,1,new QTableWidgetItem(member.alias == session_.party.leader ? tr("Leader") : tr("Member")));
        const auto unavailable = PartyRules::SupportsVitals(session_.partyVersion) ? tr("Waiting…") : tr("Not provided");
        partyMembers_->setItem(row,2,new QTableWidgetItem(member.vitalsKnown ?
            tr("%1 / %2").arg(member.hp).arg(member.hpMax) : unavailable));
        partyMembers_->setItem(row,3,new QTableWidgetItem(!member.vitalsKnown ? unavailable : member.shieldAvailable ?
            tr("%1 / %2").arg(member.shield).arg(member.shieldMax) : tr("Not provided")));
        if (member.alias == selected) partyMembers_->setCurrentCell(row,0);
    }
    const bool enabled = session_.inGame && session_.partyReady && !session_.portalTransitionActive();
    partyCreate_->setEnabled(enabled && !session_.party.id); partyLeave_->setEnabled(enabled && session_.party.id); partySync_->setEnabled(enabled);
    const bool leader = enabled && session_.party.leader == session_.sessionId && selectedPartyMember() && selectedPartyMember() != session_.sessionId;
    partyKick_->setEnabled(leader); partyDelegate_->setEnabled(leader);
    const bool lootAvailable = session_.inGame && session_.partyReady && PartyRules::SupportsLoot(session_.partyVersion);
    partyLootInfo_->setVisible(lootAvailable); partyLootMode_->setVisible(lootAvailable); partyLootApply_->setVisible(lootAvailable);
    if (!lootAvailable) partyLootInfo_->setText(tr("Loot settings are unavailable on this connection."));
    else if (!session_.party.id) partyLootInfo_->setText(tr("Join a party to view loot settings."));
    else if (!session_.partyLootKnown) partyLootInfo_->setText(tr("Waiting for loot settings…"));
    else {
        const QStringList names{tr("Basic"),tr("Sequential"),tr("Random")};
        partyLootInfo_->setText(session_.partyLootPending ? tr("Loot: %1 · Updating…").arg(names.value(session_.partyLootMode)) :
            tr("Loot: %1").arg(names.value(session_.partyLootMode)));
    }
    {
        const QSignalBlocker blocked(partyLootMode_);
        partyLootMode_->setCurrentIndex(session_.partyLootKnown ? partyLootMode_->findData(session_.partyLootMode) : -1);
    }
    partyLootMode_->setEnabled(session_.canSetPartyLootMode());
    partyLootApply_->setEnabled(session_.canSetPartyLootMode() &&
        partyLootMode_->currentData().toUInt() != session_.partyLootMode);
    refreshPartyTargets(); refreshPartyInvite(); refreshFollow();
}
void GameWindow::refreshRankings()
{
    rankings_->setRowCount(int(session_.rankings.size()));
    for (int row = 0; row < session_.rankings.size(); ++row) {
        const auto& item = session_.rankings[row]; rankings_->setItem(row,0,new QTableWidgetItem(item.name));
        rankings_->setItem(row,1,new QTableWidgetItem(QString::number(item.level))); rankings_->setItem(row,2,new QTableWidgetItem(item.guild));
        rankings_->setItem(row,3,new QTableWidgetItem(QString::number(qulonglong(item.exp))));
    }
}
} // namespace mmo::qtclient
