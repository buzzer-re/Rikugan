#pragma once
// The Rikugan full-window chat tab, kept in front of the work Rikugan does on other tabs. Main thread only, except
// that a FrontTabs list may be carried through a worker.
#include <vector>

#include <QPointer>
#include <QWidget>

class UIContext;

namespace rk::binja {

// The object name of the full-window tab's widget.
inline constexpr char kFullWindowTab[] = "rikugan_full_window";

// The window's full-window tab, or null.
QWidget* fullWindowTab(UIContext* ui);

using FrontTabs = std::vector<QPointer<QWidget>>;

// The full-window tabs that are their window's current tab: the chats the user is reading.
FrontTabs chatsInFront();

// Each of `tabs` that is no longer its window's current tab becomes it again, now and once more when the event loop
// next runs (a switch Binary Ninja posts). With `from`, only a window whose current tab is `from` (the tab Rikugan's
// work raised) is turned back: a window the user moved on to another tab stays there.
void bringBack(const FrontTabs& tabs, QWidget* from = nullptr);

// Work on another tab that must not take the user out of the full-window chat: the chats in front when it is made
// come back to the front when it goes.
class ChatInFront {
public:
    ChatInFront() : tabs_(chatsInFront()) {}
    ~ChatInFront() { bringBack(tabs_); }
    ChatInFront(const ChatInFront&) = delete;
    ChatInFront& operator=(const ChatInFront&) = delete;

    // a full-window chat is in front
    explicit operator bool() const { return !tabs_.empty(); }
    const FrontTabs& tabs() const { return tabs_; }

private:
    FrontTabs tabs_;
};

}  // namespace rk::binja
