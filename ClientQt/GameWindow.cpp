#include "GameWindow.h"
#include <PartyRules.h>

#include <QComboBox>
#include <QApplication>
#include <QAbstractSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QKeyEvent>
#include <QLineEdit>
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
QString className(unsigned index)
{ return QStringList{QStringLiteral("Warrior"),QStringLiteral("Mage"),QStringLiteral("Archer"),QStringLiteral("Assassin")}.value(int(index)); }
QString rankName(unsigned rank)
{ return QStringList{QStringLiteral("Member"),QStringLiteral("Officer"),QStringLiteral("Vice leader"),QStringLiteral("Leader")}.value(int(rank)); }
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
        "QStatusBar{background:#102028;color:#94b1b9;}"));
    pages_ = new QStackedWidget(this); pages_->addWidget(makeLogin()); pages_->addWidget(makeGame()); setCentralWidget(pages_);
    session_.changed = [this](unsigned flags) { refresh(flags); };
    session_.chatAdded = [this](const QString& message) { chat_->appendPlainText(message); };
    session_.error = [this](const QString& message) { error_->setText(message); statusBar()->showMessage(message,7000); };
    session_.loginRequired = [this] { requireDestinationLogin(); };
    auto* deathTimer = new QTimer(this); deathTimer->setInterval(100);
    connect(deathTimer,&QTimer::timeout,this,[this] { refreshDeath(); }); deathTimer->start();
    auto* partyTimer = new QTimer(this); partyTimer->setInterval(250);
    connect(partyTimer,&QTimer::timeout,this,[this] { refreshPartyInvite(); }); partyTimer->start();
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
    error_ = new QLabel(card); error_->setWordWrap(true); error_->setStyleSheet(QStringLiteral("color:#e6aa96;")); layout->addWidget(error_);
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
    auto* page = new QWidget(this); auto* layout = new QVBoxLayout(page); layout->setContentsMargins(12,10,12,8);
    auto* header = new QHBoxLayout;
    identity_ = new QLabel(page); identity_->setStyleSheet(QStringLiteral("font-size:16px;font-weight:600;")); header->addWidget(identity_,1);
    auto* bars = new QWidget(page); auto* barLayout = new QVBoxLayout(bars); barLayout->setContentsMargins(0,0,0,0); barLayout->setSpacing(3);
    hp_ = new QProgressBar(bars); mp_ = new QProgressBar(bars); xp_ = new QProgressBar(bars);
    mp_->setObjectName(QStringLiteral("mana")); xp_->setObjectName(QStringLiteral("experience")); bars->setMinimumWidth(270); bars->setMaximumWidth(380);
    barLayout->addWidget(hp_); barLayout->addWidget(mp_); barLayout->addWidget(xp_); header->addWidget(bars,1);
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
    tabs->addTab(makeChat(),tr("Chat")); partyPage_ = makeParty(); tabs->addTab(partyPage_,tr("Party · P"));
    tabs->addTab(makeInventory(),tr("Inventory")); tabs->addTab(makeGuild(),tr("Guild")); tabs->addTab(makeRankings(),tr("Rankings"));
    split->addWidget(world_); split->addWidget(tabs); split->setStretchFactor(0,3); split->setStretchFactor(1,1); split->setSizes({900,360}); layout->addWidget(split,1);
    gameplayActions_ = new QWidget(page); auto* actions = new QHBoxLayout(gameplayActions_);
    actions->setContentsMargins(0,0,0,0);
    auto* attack = button(tr("Attack · Space"),page); connect(attack,&QPushButton::clicked,world_,[this] { world_->attack(); world_->setFocus(); }); actions->addWidget(attack);
    auto* pickup = button(tr("Pick up · E"),page); connect(pickup,&QPushButton::clicked,world_,[this] { world_->pickup(); world_->setFocus(); }); actions->addWidget(pickup);
    for (unsigned slot = 0; slot < 4; ++slot) {
        auto* skill = button(tr("Skill %1").arg(slot+1),page);
        connect(skill,&QPushButton::clicked,this,[this,slot] { session_.skill(slot,world_->selectedMonster(),world_->selectedPosition()); world_->setFocus(); }); actions->addWidget(skill);
    }
    actions->addStretch(); layout->addWidget(gameplayActions_);
    auto* hint = new QLabel(tr("WASD / arrows to move  ·  Click ground to walk  ·  Right-click a monster to attack  ·  Mouse wheel to zoom"),page);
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
    members_ = table({tr("Member"),tr("Rank")},page); layout->addWidget(members_,1);
    auto* admin = new QHBoxLayout; promote_ = button(tr("Promote"),page); demote_ = button(tr("Demote"),page); transfer_ = button(tr("Transfer leader"),page);
    admin->addWidget(promote_); admin->addWidget(demote_); admin->addWidget(transfer_); layout->addLayout(admin);
    connect(promote_,&QPushButton::clicked,this,[this] { session_.setGuildRank(selectedMember(),1); });
    connect(demote_,&QPushButton::clicked,this,[this] { session_.setGuildRank(selectedMember(),0); });
    connect(transfer_,&QPushButton::clicked,this,[this] { session_.transferGuild(selectedMember()); });
    connect(members_,&QTableWidget::itemSelectionChanged,this,[this] {
        const bool allowed = session_.guild.leader == session_.sessionId && selectedMember() && selectedMember() != session_.sessionId;
        promote_->setEnabled(allowed); demote_->setEnabled(allowed); transfer_->setEnabled(allowed);
    });
    auto* createRow = new QHBoxLayout; guildName_ = new QLineEdit(page); guildName_->setPlaceholderText(tr("New guild name")); guildName_->setMaxLength(31);
    auto* create = button(tr("Create"),page); createRow->addWidget(guildName_,1); createRow->addWidget(create); layout->addLayout(createRow);
    connect(create,&QPushButton::clicked,this,[this] { if (!session_.createGuild(guildName_->text().trimmed())) statusBar()->showMessage(tr("Enter a valid guild name."),5000); });
    auto* joinRow = new QHBoxLayout; guildId_ = new QLineEdit(page); guildId_->setPlaceholderText(tr("Guild ID")); guildId_->setMaximumWidth(110);
    auto* join = button(tr("Join"),page); auto* leave = button(tr("Leave"),page); joinRow->addWidget(guildId_); joinRow->addWidget(join); joinRow->addWidget(leave); layout->addLayout(joinRow);
    connect(join,&QPushButton::clicked,this,[this] { bool ok = false; const auto id = guildId_->text().toUInt(&ok); if (ok && id) session_.joinGuild(id); });
    connect(leave,&QPushButton::clicked,this,[this] { session_.leaveGuild(); }); return page;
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
    rankings_ = table({tr("Player"),tr("Level"),tr("Guild")},page); layout->addWidget(rankings_,1);
    auto* refresh = button(tr("Refresh rankings"),page); connect(refresh,&QPushButton::clicked,this,[this] { session_.requestRankings(); }); layout->addWidget(refresh); return page;
}
void GameWindow::setLoginRequest(const LoginRequest& request)
{
    destinationLoginRequired_ = false;
    transport_ = request.transport;
    adaptiveInterpolation_ = request.adaptiveInterpolation;
    partyVersion_ = request.partyVersion;
    host_->setText(request.host); port_->setValue(request.port); username_->setText(request.username);
    password_->setText(request.password); character_->setText(request.character); characterClass_->setCurrentIndex(request.characterClass);
}
void GameWindow::startLogin(bool createAccount)
{
    LoginRequest request; request.host = host_->text(); request.port = quint16(port_->value());
    request.transport = transport_;
    request.adaptiveInterpolation = adaptiveInterpolation_;
    request.partyVersion = partyVersion_;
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
        const bool editing = qobject_cast<QLineEdit*>(focus) || qobject_cast<QTextEdit*>(focus) ||
            qobject_cast<QPlainTextEdit*>(focus) || qobject_cast<QAbstractSpinBox*>(focus);
        if (key->key() == Qt::Key_P && key->modifiers() == Qt::NoModifier && !editing &&
            focus && (focus == this || isAncestorOf(focus))) {
            if (!key->isAutoRepeat()) {
                world_->stopActions(); static_cast<QTabWidget*>(gameplayTabs_)->setCurrentWidget(partyPage_); partyMembers_->setFocus();
            }
            return true;
        }
    }
    return QMainWindow::eventFilter(watched,event);
}
void GameWindow::refresh(unsigned flags)
{
    refreshDeath();
    if (flags & GameSession::Connection) {
        const bool transitioning = session_.portalTransitionActive();
        const auto status = destinationLoginRequired_ ? tr("目的地已保存，請重新登入") : session_.status;
        pages_->setCurrentIndex(session_.inGame || transitioning ? 1 : 0); loginStatus_->setText(status);
        login_->setEnabled(!session_.busy && !transitioning); register_->setEnabled(!session_.busy && !transitioning); statusBar()->showMessage(status);
        world_->setEnabled(!transitioning); gameplayActions_->setEnabled(!transitioning); gameplayTabs_->setEnabled(!transitioning);
        if (transitioning) world_->stopActions();
        if (session_.inGame && !wasInGame_) { password_->clear(); world_->setFocus(); }
        wasInGame_ = session_.inGame;
    }
    if (flags & GameSession::Stats) {
        identity_->setText(tr("%1  ·  Lv %2 %3").arg(session_.local.name).arg(session_.local.level).arg(className(session_.local.characterClass)));
        hp_->setRange(0,std::max(1,session_.local.maxHp)); hp_->setValue(session_.local.hp); hp_->setFormat(tr("HP %v / %m"));
        mp_->setRange(0,std::max(1,session_.local.maxMp)); mp_->setValue(session_.local.mp); mp_->setFormat(tr("MP %v / %m"));
        xp_->setRange(0,int(std::min<uint32_t>(session_.requiredExp,INT_MAX))); xp_->setValue(int(std::min<uint32_t>(session_.exp,INT_MAX))); xp_->setFormat(tr("EXP %v / %m"));
    }
    if (flags & GameSession::Inventory) refreshInventory();
    if (flags & GameSession::GuildChanged) refreshGuild();
    if (flags & (GameSession::PartyChanged|GameSession::Connection)) refreshParty();
    if (flags & (GameSession::FollowChanged|GameSession::World|GameSession::Stats|GameSession::Connection)) refreshFollow();
    if (flags & GameSession::Rankings) refreshRankings();
    if (flags & GameSession::World) { world_->update(); refreshPartyTargets(); }
}
void GameWindow::refreshDeath()
{
    const bool dead = session_.isDead(); deathPanel_->setVisible(dead);
    if (dead) world_->stopActions();
    const int delay = session_.respawnDelayMs();
    respawn_->setEnabled(dead && !session_.respawnPending && !delay && !session_.portalTransitionActive());
    deathStatus_->setText(session_.respawnPending ? tr("Waiting for respawn…") :
        delay ? tr("You have fallen. Respawn available in %1 s.").arg((delay+999)/1000) : tr("You have fallen. Ready to respawn."));
}
void GameWindow::refreshInventory()
{
    const auto selected = selectedItem(); inventory_->setRowCount(0);
    const QStringList types{tr("Weapon"),tr("Armor"),tr("Helmet"),tr("Shield"),tr("Potion"),tr("Scroll"),tr("Material")};
    for (size_t slot = 0; slot < session_.inventory.size(); ++slot) {
        const auto& item = session_.inventory[slot]; if (!item.itemId || !item.quantity) continue;
        const int row = inventory_->rowCount(); inventory_->insertRow(row);
        auto* index = new QTableWidgetItem(QString::number(slot+1)); index->setData(Qt::UserRole,uint(slot)); inventory_->setItem(row,0,index);
        inventory_->setItem(row,1,new QTableWidgetItem(item.name)); inventory_->setItem(row,2,new QTableWidgetItem(QString::number(item.quantity)));
        inventory_->setItem(row,3,new QTableWidgetItem(types.value(item.type)));
        if (item.itemId == selected) inventory_->setCurrentCell(row,0);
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
    }
}
} // namespace mmo::qtclient
