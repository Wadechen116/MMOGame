#include "PartyRosterPanelV2.h"
#include <QCoreApplication>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QItemSelectionModel>
#include <QVariant>
#include <QPalette>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QVBoxLayout>
namespace mmo::qtclient {
namespace { QString text(const char* source) { return QCoreApplication::translate("MMOGameUI",source); } }
PartyRosterPanelV2::PartyRosterPanelV2(QWidget* parent) : QWidget(parent)
{
    qRegisterMetaType<PartyRosterIntentV2>();
    setObjectName(QStringLiteral("partyRosterPanelV2"));
    auto* layout = new QVBoxLayout(this);
    status_ = new QLabel(this); status_->setObjectName(QStringLiteral("partyRosterV2Status")); status_->setWordWrap(true);
    layout->addWidget(status_);
    members_ = new QTableWidget(0,4,this); members_->setObjectName(QStringLiteral("partyRosterV2Members"));
    members_->setHorizontalHeaderLabels({text("Player"),text("Role"),text("Status"),text("HP")});
    members_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    members_->setSelectionBehavior(QAbstractItemView::SelectRows);
    members_->setSelectionMode(QAbstractItemView::SingleSelection);
    members_->setSortingEnabled(false); members_->verticalHeader()->hide();
    members_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    members_->horizontalHeader()->setSectionResizeMode(0,QHeaderView::Stretch);
    layout->addWidget(members_);
    auto* actions = new QHBoxLayout;
    const auto button = [&](const char* label,const char* name,PartyRosterIntentV2::Kind kind) {
        auto* value = new QPushButton(text(label),this); value->setObjectName(QString::fromLatin1(name));
        connect(value,&QPushButton::clicked,this,[this,kind] { request(kind); }); actions->addWidget(value); return value;
    };
    sync_ = button("Refresh","partyRosterV2Sync",PartyRosterIntentV2::Kind::Sync);
    invite_ = button("Invite","partyRosterV2Invite",PartyRosterIntentV2::Kind::InviteDialog);
    loot_ = button("Loot settings","partyRosterV2Loot",PartyRosterIntentV2::Kind::LootDialog);
    kick_ = button("Kick selected","partyRosterV2Kick",PartyRosterIntentV2::Kind::Kick);
    delegate_ = button("Delegate leader","partyRosterV2Delegate",PartyRosterIntentV2::Kind::Delegate);
    layout->addLayout(actions);
    connect(members_,&QTableWidget::itemSelectionChanged,this,[this] { updateActions(); });
    rebuild(0);
}
std::uint64_t PartyRosterPanelV2::selectedCharacter() const
{
    const int row = members_->currentRow();
    if (row < 0 || !members_->selectionModel()->hasSelection()) return 0;
    const auto* item = members_->item(row,0);
    return item ? item->data(Qt::UserRole).toULongLong() : 0;
}
void PartyRosterPanelV2::setState(const State& state,std::uint64_t now)
{
    rebuild(model_.Capture(state,now,selectedCharacter()));
}
void PartyRosterPanelV2::advanceTime(std::uint64_t now)
{
    model_.Advance(now); rebuild(selectedCharacter());
}
void PartyRosterPanelV2::rebuild(std::uint64_t preserve)
{
    const auto& roster = model_.Roster();
    if (model_.KnownNoParty()) status_->setText(text("Not in a party · Up to %1 members").arg(int(State::MaxMembers)));
    else if (!model_.Usable()) status_->setText(model_.HasCache() ? text("Party information is unavailable. Showing cached members.") :
        text("Party operations are temporarily unavailable."));
    else if (model_.WaitingForSync()) status_->setText(text("Waiting for party sync"));
    else status_->setText(text("Party · %1/%2 members").arg(int(roster.count)).arg(int(State::MaxMembers)));
    const QSignalBlocker blocked(members_);
    members_->setRowCount(0);
    for (std::size_t i = 0;i < model_.Count();++i) {
        const auto& value = roster.members[i]; const auto name = value.Name(); const auto* extra = model_.Metadata(i);
        const int row = members_->rowCount(); members_->insertRow(row);
        auto* label = new QTableWidgetItem(QString::fromUtf8(name.data(),qsizetype(name.size())));
        label->setData(Qt::UserRole,QVariant::fromValue(qulonglong(value.characterRef))); members_->setItem(row,0,label);
        members_->setItem(row,1,new QTableWidgetItem(text(value.characterRef == model_.StoredLeader() ? "Leader" : "Member")));
        QString presence;
        if (value.locationState == PartyRosterV2::Location::OfflineGrace) {
            const auto remaining = model_.GraceRemaining(i);
            presence = !model_.Usable() ? text("Offline") : !remaining ? text("Waiting for party sync") :
                text("Offline · %1 s").arg((remaining+999)/1000);
        } else presence = text("Online");
        members_->setItem(row,2,new QTableWidgetItem(presence));
        members_->setItem(row,3,new QTableWidgetItem(model_.VitalsKnown(i) && extra ?
            text("%1 / %2").arg(extra->hp).arg(extra->maxHp) : text("Unknown")));
        if (!model_.Usable()) for (int column = 0;column < 4;++column)
            members_->item(row,column)->setForeground(palette().color(QPalette::Disabled,QPalette::Text));
        if (value.characterRef == preserve) members_->setCurrentCell(row,0);
    }
    if (!preserve || !model_.FindMember(preserve)) { members_->clearSelection(); members_->setCurrentCell(-1,-1); }
    members_->setEnabled(model_.Usable()); updateActions();
}
void PartyRosterPanelV2::updateActions()
{
    using Kind = PartyRosterIntentV2::Kind;
    const auto target = selectedCharacter();
    sync_->setEnabled(model_.Can(Kind::Sync)); invite_->setEnabled(model_.Can(Kind::InviteDialog));
    loot_->setEnabled(model_.Can(Kind::LootDialog)); kick_->setEnabled(model_.Can(Kind::Kick,target));
    delegate_->setEnabled(model_.Can(Kind::Delegate,target));
}
void PartyRosterPanelV2::request(PartyRosterIntentV2::Kind kind)
{
    PartyRosterIntentV2 intent;
    if (model_.MakeIntent(kind,selectedCharacter(),intent)) Q_EMIT intentRequested(intent);
}
} // namespace mmo::qtclient
