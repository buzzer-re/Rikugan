#pragma once
// The panel's top line: the chat title (opens the chat switcher), the database's pages (findings, artifacts), the
// host's MCP server switch (Binary Ninja), the full-window button (Binary Ninja's sidebar), the command palette, a new
// chat and the overflow menu (fork, rename, export, delete, undo, bulk renamer, agents, settings).
#include <array>

#include <QWidget>

QT_FORWARD_DECLARE_CLASS(QAction)
QT_FORWARD_DECLARE_CLASS(QMenu)
QT_FORWARD_DECLARE_CLASS(QToolButton)

namespace rk::ui {

// The database's pages the header opens, each with a button and a count.
enum class HeaderPage { Findings = 0, Artifacts = 1, Rooms = 2 };
constexpr int kHeaderPages = 3;

class ConsoleHeader : public QWidget {
    Q_OBJECT
public:
    explicit ConsoleHeader(QWidget* parent = nullptr);

    // `icon` is a painted kind (Theme.h kindIcon): chat, plug (connect a model), agent (a subagent's conversation)
    void setTitle(const QString& title, const QString& icon = QStringLiteral("chat"));
    void setChatActionsEnabled(bool enabled);
    void setUndoAvailable(bool available);
    // The host MCP switch: shown only on a host with an MCP server.
    void setHostMcp(bool shown, bool on, bool busy, const QString& tooltip);
    // The full-window toggle, shown only where the host offers one: expands a sidebar panel into a window-sized tab
    // (`full` false), or takes that tab back to the sidebar (`full` true).
    void setWindowToggle(bool shown, bool full);
    // A page button: its count (shown in its label when there is room; Findings counts what is not settled yet,
    // Artifacts every artifact, Rooms the messages not read yet) and whether that page is open.
    void setPageButton(HeaderPage page, int count, bool open);
    // Only with a database; Rooms only where the host holds several databases (IrcBridge.h).
    void setPageButtonsShown(bool shown, bool rooms);
    static QString pageName(HeaderPage p);
    static QString pageTip(HeaderPage p);
    QWidget* titleButton() const;

Q_SIGNALS:
    void switcherRequested();
    void paletteRequested();
    void newChatRequested();
    void forkRequested();
    void renameRequested();
    void exportRequested();      // Markdown, chosen file
    void exportHtmlRequested();  // omc's HTML export next to the database
    void deleteRequested();
    void undoRequested();
    void agentsRequested();
    void renamerRequested();
    void settingsRequested();
    void hostMcpClicked();
    void windowToggleRequested();
    void pageRequested(rk::ui::HeaderPage page);

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    void restyle();
    // a narrow header (Binary Ninja's sidebar) keeps the title: the palette and MCP buttons drop their words first
    void fit();
    QToolButton* title_ = nullptr;
    QString titleIcon_ = QStringLiteral("chat");
    QToolButton* mcp_ = nullptr;
    bool mcpOn_ = false;
    bool mcpBusy_ = false;
    QToolButton* full_ = nullptr;
    struct PageButton {
        QToolButton* button = nullptr;
        int count = 0;
        bool open = false;
    };
    std::array<PageButton, kHeaderPages> pages_;
    bool fullWindow_ = false;
    QToolButton* palette_ = nullptr;
    QToolButton* add_ = nullptr;
    QToolButton* more_ = nullptr;
    QMenu* menu_ = nullptr;
    QList<QAction*> chatActions_;
    QAction* undo_ = nullptr;
};

}  // namespace rk::ui
