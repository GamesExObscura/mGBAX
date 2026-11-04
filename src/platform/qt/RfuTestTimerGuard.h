/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <QObject>
#include <QEvent>
#include <QReadWriteLock>

#if defined(BUILD_SDL_INPUT)
extern QReadWriteLock s_eventsRwLock;
#endif

namespace QGBA {
// Private replay/self-test helper. SDL's Windows device scan can pump nested
// Qt timer messages while holding its global input write lock. Deferring those
// nested timers avoids interrupting a core that is waiting to poll that lock,
// or recursively entering another window's SDL device scan. Normal app startup
// does not instantiate this filter.
class RfuTestTimerGuard : public QObject {
public:
    explicit RfuTestTimerGuard(QObject* application) { application->installEventFilter(this); }
protected:
    bool eventFilter(QObject*, QEvent* event) override {
#if defined(BUILD_SDL_INPUT)
        if (event->type() == QEvent::Timer) {
            if (!s_eventsRwLock.tryLockForRead(0)) return true;
            s_eventsRwLock.unlock();
        }
#endif
        return false;
    }
};
}
