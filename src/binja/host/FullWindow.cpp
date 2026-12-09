#include "binja/host/FullWindow.h"

#include <QTimer>

#include <uicontext.h>

#include "common/util/ModuleLifetime.h"

namespace rk::binja {

QWidget* fullWindowTab(UIContext* ui) {
    for (QWidget* tab : ui->getTabs())
        if (tab->objectName() == QLatin1String(kFullWindowTab)) return tab;
    return nullptr;
}

FrontTabs chatsInFront() {
    FrontTabs out;
    for (UIContext* ui : UIContext::allContexts())
        if (QWidget* tab = ui->getCurrentTab(); tab && tab->objectName() == QLatin1String(kFullWindowTab))
            out.emplace_back(tab);
    return out;
}

void bringBack(const FrontTabs& tabs, QWidget* from) {
    if (tabs.empty()) return;
    const bool onlyFrom = from != nullptr;
    const auto restore = [tabs, onlyFrom, raised = QPointer<QWidget>(from)] {
        for (const QPointer<QWidget>& tab : tabs) {
            UIContext* ui = tab ? UIContext::contextForWidget(tab) : nullptr;
            if (!ui) continue;
            QWidget* current = ui->getCurrentTab();
            if (current == tab || (onlyFrom && current != raised)) continue;
            ui->activateTab(tab);
        }
    };
    restore();
    QTimer::singleShot(0, uiAnchor(), restore);
}

}  // namespace rk::binja
