#pragma once
// The panel's top line: the chat title (opens the chat switcher), the database's findings, the host's MCP server
// switch (Binary Ninja), the full-window button (Binary Ninja's sidebar), the command palette, a new chat and the
// overflow menu (fork, rename, export, delete, undo, bulk renamer, agents, settings).
#include <QWidget>

QT_FORWARD_DECLARE_CLASS(QAction)
QT_FORWARD_DECLARE_CLASS(QMenu)
QT_FORWARD_DECLARE_CLASS(QToolButton)

namespace rk::ui {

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
    // The Findings button: how many findings are not settled yet (drafts and those being checked, shown in its label
    // when there is room), and whether the Findings page is open.
    void setFindings(int count, bool open);
    void setFindingsShown(bool shown);  // only with a database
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
    void findingsRequested();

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
    QToolButton* findings_ = nullptr;
    int findingCount_ = 0;
    bool findingsOpen_ = false;
    bool fullWindow_ = false;
    QToolButton* palette_ = nullptr;
    QToolButton* add_ = nullptr;
    QToolButton* more_ = nullptr;
    QMenu* menu_ = nullptr;
    QList<QAction*> chatActions_;
    QAction* undo_ = nullptr;
};

}  // namespace rk::ui
