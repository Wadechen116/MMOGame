#pragma once
#include "PartyRosterPanelV2Model.h"
#include <QMetaType>
#include <QWidget>

class QLabel;
class QPushButton;
class QTableWidget;
namespace mmo::qtclient {
// Standalone next-profile presentation only; no GameSession/wire/Core pointer
// and no activation from the legacy GameWindow. Copies at most seven typed rows.
class PartyRosterPanelV2 final : public QWidget {
    Q_OBJECT
public:
    using State = PartyRosterPanelV2Model::State;
    explicit PartyRosterPanelV2(QWidget* parent = nullptr);
    // Owner ticks Core first. Clicks validate only the latest rendered copy;
    // the host must revalidate current Core before constructing any request.
    void setState(const State& state,std::uint64_t monotonicNow);
    // Same capture timeline; grace0 only waits. No query/election/removal occurs.
    void advanceTime(std::uint64_t monotonicNow);
    std::uint64_t selectedCharacter() const;
Q_SIGNALS:
    void intentRequested(const mmo::qtclient::PartyRosterIntentV2& intent);
private:
    void rebuild(std::uint64_t preserveSelection);
    void updateActions();
    void request(PartyRosterIntentV2::Kind kind);
    PartyRosterPanelV2Model model_;
    QLabel* status_ = nullptr;
    QTableWidget* members_ = nullptr;
    QPushButton *sync_ = nullptr,*invite_ = nullptr,*loot_ = nullptr,*kick_ = nullptr,*delegate_ = nullptr;
};
} // namespace mmo::qtclient
Q_DECLARE_METATYPE(mmo::qtclient::PartyRosterIntentV2)
