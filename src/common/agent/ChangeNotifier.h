#pragma once
// A database store's change signal (Notebook, ArtifactStore): lives on the UI thread, changed(id) after every change
// ("" when several changed at once), posted from whichever thread made the change.
#include <QObject>
#include <QPointer>
#include <QString>

namespace rk {

class ChangeNotifier : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

    // A notifier parented to the UI anchor. Construct on the UI thread.
    static QPointer<ChangeNotifier> create();
    // changed(id) on the UI thread, from any thread.
    static void post(const QPointer<ChangeNotifier>& n, const QString& id);
    // Deletes it now when called on its thread, else later: a store can go away inside Qt's own teardown (its last
    // reference dropped while QApplication clears posted events), where a deleteLater would wait on the lock Qt holds.
    static void dispose(QPointer<ChangeNotifier>& n);

Q_SIGNALS:
    void changed(const QString& id);
};

}  // namespace rk
