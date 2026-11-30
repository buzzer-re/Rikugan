#include "common/agent/ChangeNotifier.h"

#include <QMetaObject>
#include <QThread>

#include "common/util/ModuleLifetime.h"

namespace rk {

QPointer<ChangeNotifier> ChangeNotifier::create() { return new ChangeNotifier(uiAnchor()); }

void ChangeNotifier::post(const QPointer<ChangeNotifier>& n, const QString& id) {
    QMetaObject::invokeMethod(uiAnchor(), [n, id] {
        if (n) Q_EMIT n->changed(id);
    }, Qt::QueuedConnection);
}

void ChangeNotifier::dispose(QPointer<ChangeNotifier>& n) {
    if (!n) return;
    if (n->thread() == QThread::currentThread()) delete n.data();
    else n->deleteLater();
    n = nullptr;
}

}  // namespace rk
