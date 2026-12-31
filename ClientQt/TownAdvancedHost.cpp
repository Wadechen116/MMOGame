#include "GameWindow.h"
#include <QTabWidget>

namespace mmo::qtclient {
void GameWindow::refreshAdvancedTown()
{
    if (!advancedTownPanel_) return;
    TownAdvancedPanel::View view;
    view.accepted = session_.advancedTownAccepted(); view.enabled = view.accepted && !session_.portalTransitionActive();
    view.connected = session_.wire.isConnected(); view.inGame = session_.inGame;
    view.alive = !session_.isDead(); view.contextOpen = session_.townDialogOpen;
    view.allowRosterActions = !session_.portalTransitionActive();
    view.pending = session_.townRequestPending() || session_.equipmentRequestPending();
    view.resultText = session_.advancedTownStatus;
    view.walletKnown = session_.townWalletKnown; view.wallet = session_.townWallet.balance;
    view.catalogKnown = session_.townPetCatalogKnown; view.catalog = session_.townPetCatalog;
    const auto& state = session_.advancedTownState();
    view.rosterKnown = state.HasRoster(); view.roster = state.Roster();
    if (view.contextOpen) {
        view.npcId = session_.townDialog.npcId; view.contextId = session_.townDialog.contextId;
        view.services = session_.townDialog.services; view.inRange = session_.townNpcInRange(view.npcId);
        const auto npc = session_.townNpcs.constFind(view.npcId);
        if (npc != session_.townNpcs.cend()) view.npcName = npc->name;
    }
    if (advancedPetPanel_) {
        auto petView = view; petView.contextOpen = false; petView.inRange = false;
        petView.services = 0; petView.npcId = 0; petView.contextId = 0; petView.npcName.clear();
        auto* tabs = static_cast<QTabWidget*>(gameplayTabs_);
        tabs->setTabVisible(tabs->indexOf(advancedPetPanel_),view.enabled && view.inGame);
        if (!advancedPetPanel_->setView(petView)) advancedPetPanel_->setEnabled(false);
        else advancedPetPanel_->setEnabled(true);
    }
    advancedTownPanel_->setVisible(view.enabled && (view.services & (TownAdvancedWire::Goddess|TownAdvancedWire::Pet)));
    if (!advancedTownPanel_->setView(view)) advancedTownPanel_->setEnabled(false);
    else advancedTownPanel_->setEnabled(true);
}
} // namespace mmo::qtclient
