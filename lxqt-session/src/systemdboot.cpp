/* BEGIN_COMMON_COPYRIGHT_HEADER
 * (c)LGPL2+
 *
 * LXQt - a lightweight, Qt based, desktop toolset
 * https://lxqt.org/
 *
 * Copyright: 2026 LXQt team
 *
 * This program or library is free software; you can redistribute it
 * and/or modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.

 * You should have received a copy of the GNU Lesser General
 * Public License along with this library; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301 USA
 *
 * END_COMMON_COPYRIGHT_HEADER */

#include "systemdboot.h"

#include <LXQt/Globals>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDBusVariant>
#include <QEventLoop>
#include <QProcessEnvironment>
#include <QTimer>
#include <QDebug>

namespace {

// Failsafe timeout (in milliseconds) before forcing coordinator exit if systemd
// misses or delays the target unit's JobRemoved/UnitRemoved signal during shutdown.
// Kept long enough (25s) to let heavy user applications in graphical-session.target
// flush state and terminate cleanly before the display manager tears down X11/Wayland.
constexpr int ShutdownFailsafeTimeoutMs = 25000;

// Maximum time (in milliseconds) to wait for a previous session's stop job
// ("deactivating" state, e.g. during fast autologin re-entry) to complete.
constexpr int PreviousSessionWaitTimeoutMs = 5000;

// Variables exported to systemd --user before starting the session target.
// Intentionally excludes XDG_RUNTIME_DIR, as systemd --user already manages
// its own runtime directory.
QStringList exportEnvironmentKeys()
{
    return {
        QSL("DISPLAY"),
        QSL("XAUTHORITY"),
        QSL("WAYLAND_DISPLAY"),
        QSL("PATH"),
        QSL("LANG"),
        QSL("LC_ALL"),
        QSL("LC_CTYPE"),
        QSL("LC_MESSAGES"),
        QSL("LC_COLLATE"),
        QSL("LC_MONETARY"),
        QSL("LC_NUMERIC"),
        QSL("LC_TIME"),
        QSL("SSH_AUTH_SOCK"),
        QSL("XDG_CURRENT_DESKTOP"),
        QSL("XDG_SESSION_TYPE"),
        QSL("XDG_SESSION_DESKTOP"),
        QSL("XDG_SESSION_ID"),
        QSL("XDG_SEAT"),
        QSL("XDG_VTNR"),
        QSL("XDG_DATA_DIRS"),
        QSL("XDG_CONFIG_DIRS"),
        QSL("XDG_DATA_HOME"),
        QSL("XDG_CONFIG_HOME"),
        QSL("XDG_CACHE_HOME"),
        QSL("XDG_MENU_PREFIX"),
        QSL("QT_PLATFORM_PLUGIN"),
        QSL("QT_QPA_PLATFORM"),
        QSL("QT_QPA_PLATFORMTHEME"),
        QSL("QT_AUTO_SCREEN_SCALE_FACTOR"),
        QSL("QT_ACCESSIBILITY"),
        QSL("QT_EXCLUDE_GENERIC_BEARER"),
        QSL("QT_QUICK_CONTROLS_STYLE"),
        QSL("SAL_USE_VCLPLUGIN"),
        QSL("XCURSOR_THEME"),
        QSL("XCURSOR_SIZE"),
        QSL("LXQT_SESSION_CONFIG"),
        QSL("LXQT_SESSION_WM")
    };
}

// Subset of session-specific variables unset on logout.
// Base XDG paths, PATH, and locale variables are preserved so long-lived
// background user services (e.g., PipeWire, tmux) keep working.
QStringList sessionOnlyEnvironmentKeys()
{
    return {
        QSL("DISPLAY"),
        QSL("XAUTHORITY"),
        QSL("WAYLAND_DISPLAY"),
        QSL("SSH_AUTH_SOCK"),
        QSL("XDG_CURRENT_DESKTOP"),
        QSL("XDG_SESSION_TYPE"),
        QSL("XDG_SESSION_DESKTOP"),
        QSL("XDG_SESSION_ID"),
        QSL("XDG_SEAT"),
        QSL("XDG_VTNR"),
        QSL("XDG_MENU_PREFIX"),
        QSL("QT_PLATFORM_PLUGIN"),
        QSL("QT_QPA_PLATFORM"),
        QSL("QT_QPA_PLATFORMTHEME"),
        QSL("QT_AUTO_SCREEN_SCALE_FACTOR"),
        QSL("QT_ACCESSIBILITY"),
        QSL("QT_EXCLUDE_GENERIC_BEARER"),
        QSL("QT_QUICK_CONTROLS_STYLE"),
        QSL("SAL_USE_VCLPLUGIN"),
        QSL("XCURSOR_THEME"),
        QSL("XCURSOR_SIZE"),
        QSL("LXQT_SESSION_CONFIG"),
        QSL("LXQT_SESSION_WM")
    };
}

// Queries systemd over D-Bus for the unit's ActiveState (e.g. "active",
// "activating", "deactivating", "inactive", "failed"). Returns empty if unloaded.
QString getUnitActiveState(QDBusConnection &bus, QDBusInterface &systemd, const QString &unitName)
{
    QDBusReply<QDBusObjectPath> unitPath = systemd.call(QSL("GetUnit"), unitName);
    if (!unitPath.isValid()) {
        return QString();
    }

    QDBusMessage getStateMsg = QDBusMessage::createMethodCall(
        QSL("org.freedesktop.systemd1"),
        unitPath.value().path(),
        QSL("org.freedesktop.DBus.Properties"),
        QSL("Get")
    );
    getStateMsg << QSL("org.freedesktop.systemd1.Unit")
                << QSL("ActiveState");

    QDBusReply<QDBusVariant> reply = bus.call(getStateMsg, QDBus::Block, 2000);
    if (!reply.isValid()) {
        return QString();
    }

    return reply.value().variant().toString();
}

} // namespace

SystemdBoot::SystemdBoot(QObject *parent)
    : SystemdBoot(Options{}, parent)
{
}

SystemdBoot::SystemdBoot(const Options &options, QObject *parent)
    : QObject(parent)
    , m_options(options)
{
}

bool SystemdBoot::start()
{
    if (!m_bus.isConnected()) {
        return false;
    }

    QDBusInterface systemd(
        QSL("org.freedesktop.systemd1"),
        QSL("/org/freedesktop/systemd1"),
        QSL("org.freedesktop.systemd1.Manager"),
        m_bus
    );

    if (!systemd.isValid()) {
        return false;
    }

    // Bound synchronous D-Bus calls during startup to 2 seconds so a hung
    // systemd --user daemon triggers a fast fallback to direct startup.
    systemd.setTimeout(2000);

    // Enable systemd D-Bus signals and subscribe to Manager-level JobRemoved
    // and UnitRemoved signals upfront so we can wait for any tearing-down
    // session and reliably detect when our target unit stops or is unloaded.
    systemd.call(QSL("Subscribe"));
    m_bus.connect(
        QSL("org.freedesktop.systemd1"),
        QSL("/org/freedesktop/systemd1"),
        QSL("org.freedesktop.systemd1.Manager"),
        QSL("JobRemoved"),
        this,
        SLOT(onJobRemoved(uint,QDBusObjectPath,QString,QString))
    );
    m_bus.connect(
        QSL("org.freedesktop.systemd1"),
        QSL("/org/freedesktop/systemd1"),
        QSL("org.freedesktop.systemd1.Manager"),
        QSL("UnitRemoved"),
        this,
        SLOT(onUnitRemoved(QString,QDBusObjectPath))
    );

    auto unsubscribeAndAbort = [&systemd]() {
        systemd.call(QDBus::NoBlock, QSL("Unsubscribe"));
        return false;
    };

    // If a previous session is still tearing down ("deactivating", e.g. during
    // fast autologin re-entry), wait via event loop for its stop job to finish
    // before exporting new environment variables (as done in KDE startplasma).
    if (getUnitActiveState(m_bus, systemd, m_options.targetUnit) == QSL("deactivating")
        || getUnitActiveState(m_bus, systemd, QSL("graphical-session.target")) == QSL("deactivating")) {
        QEventLoop waitLoop;
        QTimer timeoutTimer;
        timeoutTimer.setSingleShot(true);
        connect(&timeoutTimer, &QTimer::timeout, &waitLoop, &QEventLoop::quit);
        connect(this, &SystemdBoot::previousSessionStopped, &waitLoop, &QEventLoop::quit);
        timeoutTimer.start(PreviousSessionWaitTimeoutMs);

        // Re-check state after arming the signal connections so we never block
        // if the previous session finished right before connect() took effect.
        if (getUnitActiveState(m_bus, systemd, m_options.targetUnit) == QSL("deactivating")
            || getUnitActiveState(m_bus, systemd, QSL("graphical-session.target")) == QSL("deactivating")) {
            waitLoop.exec();
        }
    }

    // systemd --user maintains a single global environment block per UID.
    // If a graphical session is already active (e.g., nested Wayland compositor
    // or secondary X server), avoid overwriting its DISPLAY/WAYLAND_DISPLAY
    // and fall back to direct startup in the current process instead.
    const QString targetState = getUnitActiveState(m_bus, systemd, m_options.targetUnit);
    const QString graphState = getUnitActiveState(m_bus, systemd, QSL("graphical-session.target"));
    if (targetState == QSL("active") || targetState == QSL("activating")
        || graphState == QSL("active") || graphState == QSL("activating")) {
        return unsubscribeAndAbort();
    }

    // Clear any leftover failed state from a previous crashed session.
    systemd.call(QSL("ResetFailedUnit"), m_options.targetUnit);
    systemd.call(QSL("ResetFailedUnit"), QSL("lxqt-session.service"));

    // Export session variables into the systemd --user manager before starting
    // the target so activated services inherit the display and desktop context.
    QStringList envList;
    QStringList unsetList;
    const QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const QString &key : exportEnvironmentKeys()) {
        if (key == QSL("LXQT_SESSION_CONFIG")) {
            const QString val = m_options.hasConfig ? m_options.configName : env.value(key);
            if (!val.isEmpty()) {
                envList << QSL("LXQT_SESSION_CONFIG=%1").arg(val);
            } else {
                // Always unset if not specified in CLI or current env to avoid
                // leaking stale config names from a previously crashed session.
                unsetList << QSL("LXQT_SESSION_CONFIG");
            }
            continue;
        }
        if (key == QSL("LXQT_SESSION_WM")) {
            const QString val = m_options.hasWindowManager ? m_options.windowManager : env.value(key);
            if (!val.isEmpty()) {
                envList << QSL("LXQT_SESSION_WM=%1").arg(val);
            } else {
                // Always unset if not specified in CLI or current env to avoid
                // leaking stale window manager overrides from a previously crashed session.
                unsetList << QSL("LXQT_SESSION_WM");
            }
            continue;
        }
        if (env.contains(key)) {
            envList << QSL("%1=%2").arg(key, env.value(key));
        }
    }
    if (!unsetList.isEmpty()) {
        systemd.call(QSL("UnsetEnvironment"), unsetList);
    }

    QDBusReply<void> envReply = systemd.call(QSL("SetEnvironment"), envList);
    if (!envReply.isValid()) {
        qWarning() << "SystemdBoot: failed to set environment:" << envReply.error().message();
        return unsubscribeAndAbort();
    }

    // Call StartUnit synchronously after arming the signal handler: if the unit
    // is missing or masked, we return false cleanly so main() can fall back to
    // launching SessionApplication directly.
    m_starting = true;
    QDBusReply<QDBusObjectPath> startReply = systemd.call(
        QSL("StartUnit"), m_options.targetUnit, QSL("replace")
    );
    if (!startReply.isValid()) {
        m_starting = false;
        qWarning() << "SystemdBoot: failed to start unit:" << startReply.error().message();
        stop(false);
        return false;
    }

    return true;
}

void SystemdBoot::stop(bool scheduleQuit)
{
    if (m_stopped) {
        return;
    }
    m_stopped = true;

    QDBusInterface systemd(
        QSL("org.freedesktop.systemd1"),
        QSL("/org/freedesktop/systemd1"),
        QSL("org.freedesktop.systemd1.Manager"),
        m_bus
    );
    if (systemd.isValid()) {
        // Use a short 1-second timeout with blocking calls so StopUnit and
        // UnsetEnvironment are flushed to systemd --user before the process
        // exits, without risking a 25-second D-Bus hang if systemd is unresponsive.
        systemd.setTimeout(1000);
        systemd.call(QSL("StopUnit"), m_options.targetUnit, QSL("replace"));
        systemd.call(QSL("StopUnit"), QSL("graphical-session.target"), QSL("replace"));
        systemd.call(QSL("UnsetEnvironment"), sessionOnlyEnvironmentKeys());
        systemd.call(QDBus::NoBlock, QSL("Unsubscribe"));
    }

    // Callers that immediately invoke QCoreApplication::exit(nonZero) pass
    // scheduleQuit = false so we never enqueue a competing exit code 0.
    if (!scheduleQuit) {
        return;
    }

    // Ensure the coordinator event loop always terminates even if stop() was
    // triggered externally (e.g., SIGTERM from a display manager) before
    // the target unit finished starting, or if systemd is no longer valid.
    if (m_starting || !systemd.isValid()) {
        QTimer::singleShot(0, this, []() {
            QCoreApplication::quit();
        });
    } else {
        // Arm a failsafe timeout bound to this instance's lifetime so the
        // coordinator never hangs indefinitely if shutdown signals are missed.
        QTimer::singleShot(ShutdownFailsafeTimeoutMs, this, []() {
            QCoreApplication::quit();
        });
    }
}

void SystemdBoot::onJobRemoved(uint /*id*/, const QDBusObjectPath &/*job*/, const QString &unit, const QString &result)
{
    if (!m_starting) {
        if (unit == m_options.targetUnit || unit == QSL("graphical-session.target")) {
            emit previousSessionStopped();
            // If the session target was already active and a stop job just
            // completed (e.g. triggered by BindsTo=lxqt-session.service), exit.
            if (unit == m_options.targetUnit && !m_stopped) {
                QDBusInterface systemd(
                    QSL("org.freedesktop.systemd1"),
                    QSL("/org/freedesktop/systemd1"),
                    QSL("org.freedesktop.systemd1.Manager"),
                    m_bus
                );
                systemd.setTimeout(2000);
                const QString state = getUnitActiveState(m_bus, systemd, m_options.targetUnit);
                if (state != QSL("active") && state != QSL("activating")) {
                    stop(false);
                    QCoreApplication::quit();
                }
            }
        }
        return;
    }

    if (unit != m_options.targetUnit) {
        return;
    }

    m_starting = false;

    if (result != QSL("done")) {
        qCritical() << "SystemdBoot: target start job failed with result:" << result;
        stop(false);
        QCoreApplication::exit(1);
        return;
    }

    // Target is now active; subsequent JobRemoved or UnitRemoved signals for
    // m_options.targetUnit will trigger clean coordinator shutdown.
}

void SystemdBoot::onUnitRemoved(const QString &unit, const QDBusObjectPath &/*path*/)
{
    if (!m_starting && unit == m_options.targetUnit && !m_stopped) {
        // Defer the check briefly: systemd --user emits UnitRemoved during
        // daemon-reload / daemon-reexec before re-creating the unit object.
        QTimer::singleShot(150, this, [this]() {
            if (m_stopped) {
                return;
            }
            QDBusInterface systemd(
                QSL("org.freedesktop.systemd1"),
                QSL("/org/freedesktop/systemd1"),
                QSL("org.freedesktop.systemd1.Manager"),
                m_bus
            );
            systemd.setTimeout(2000);
        const QString state = getUnitActiveState(m_bus, systemd, m_options.targetUnit);
            if (state != QSL("active") && state != QSL("activating")) {
                stop(false);
                QCoreApplication::quit();
            }
        });
    }
}
