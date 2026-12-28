/*
 * Copyright (C) 2014  Hong Jen Yee (PCMan) <pcman.tw@gmail.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */

#include "sessionapplication.h"
#include "sessiondbusadaptor.h"
#include "lxqtmodman.h"
#include "UdevNotifier.h"
#include "numlock.h"
#include "lockscreenmanager.h"
#include <unistd.h>
#include <csignal>
#include <LXQt/Settings>
#include <LXQt/Globals>
#include <QMessageBox>
#include <QProcess>
#include <QGuiApplication>
#include "log.h"

// XKB, this should be disabled in Wayland?
#include <X11/XKBlib.h>

#ifdef HAVE_SYSTEMD
#include <systemd/sd-daemon.h>
#endif

SessionApplication::SessionApplication(int& argc, char** argv) :
    LXQt::Application(argc, argv),
    lockScreenManager(new LockScreenManager(this))
{
    listenToUnixSignals({SIGINT, SIGTERM, SIGQUIT, SIGHUP});

    modman = new LXQtModuleManager;
    connect(this, &LXQt::Application::unixSignal, modman, [this] { modman->logout(true); });
    new SessionDBusAdaptor(modman);
    // connect to D-Bus and register as an object:
    registered = QDBusConnection::sessionBus().registerService(QSL("org.lxqt.session"));
    QDBusConnection::sessionBus().registerObject(QSL("/LXQtSession"), modman);

    // Wait until the event loop starts
    QTimer::singleShot(0, this, SLOT(startup()));
}

SessionApplication::~SessionApplication()
{
#ifdef HAVE_SYSTEMD
    sd_notify(0, "STOPPING=1");
#endif
    delete modman;
}

int SessionApplication::exec()
{
    if (!registered)
        return 0;
    return QCoreApplication::exec();
}

void SessionApplication::setWindowManager(const QString& windowManager)
{
    // Inherit CLI options forwarded by the SystemdBoot coordinator
    const QString wm = windowManager.isEmpty()
        ? qEnvironmentVariable("LXQT_SESSION_WM")
        : windowManager;
    modman->setWindowManager(wm);
}

void SessionApplication::setConfigName(const QString& configName)
{
    // Inherit CLI options forwarded by the SystemdBoot coordinator
    if (!configName.isEmpty()) {
        this->configName = configName;
    } else if (qEnvironmentVariableIsSet("LXQT_SESSION_CONFIG")) {
        this->configName = qEnvironmentVariable("LXQT_SESSION_CONFIG");
    } else {
        this->configName = QSL("session");
    }

    // tell the world which config file we're using.
    qputenv("LXQT_SESSION_CONFIG", this->configName.toLocal8Bit());
}

bool SessionApplication::startup()
{
    LXQt::Settings settings(configName);
    qCDebug(SESSION) << __FILE__ << ":" << __LINE__ << "Session" << configName << "about to launch (default 'session')";

    loadEnvironmentSettings(settings);

    if (!updateDBusEnvironment()) {
        QMessageBox::warning(nullptr, tr("DBus Environment"),
                tr("The DBus Activation Environment wasn't updated. Some apps might not work properly"));
    }

    // loadFontSettings(settings);

    bool isX11(QGuiApplication::platformName() == QStringLiteral("xcb"));
    if (isX11)
    {
        loadKeyboardSettings(settings);
        loadMouseSettings(settings);

#if defined(WITH_LIBUDEV_MONITOR)
        UdevNotifier * dev_notifier = new UdevNotifier{QStringLiteral("input"), this}; //will be released upon our destruction
        QTimer * dev_timer = new QTimer{this}; //will be released upon our destruction
        dev_timer->setSingleShot(true);
        dev_timer->setInterval(500); //give some time to xorg... we need to reset keyboard afterwards
        connect(dev_timer, &QTimer::timeout, this, [this]
                {
                    // XXX: is this a race? (because settings can be currently changed by lxqt-config-input)
                    //      but with such a little probablity we can live...
                    LXQt::Settings settings(configName);
                    loadKeyboardSettings(settings);
                    QProcess::startDetached(QStringLiteral("lxqt-config-input"), QStringList(QStringLiteral("--load-touchpad")));
                });
        auto const reload_input_settings = [this, dev_timer] (QString device)
                {
                    qCWarning(SESSION) << QStringLiteral("Session '%1', new or changed input device '%2', keyboard, mouse and touchpad settings will be (optionally) reloaded...").arg(configName,device);
                    dev_timer->start();
                };
        connect(dev_notifier, &UdevNotifier::deviceAdded, this, reload_input_settings);
        // Xorg re-adds the device with default settings also on "change" (e.g. "udevadm trigger -c change")
        connect(dev_notifier, &UdevNotifier::deviceChanged, this, reload_input_settings);

        // Detect display connection:
        // Intel i915 doesn't updates display status properly. The command xrandr must be run to
        // update display status or run:
        // # echo detect > status
        // at /sys/devices/pciXXX/drm/cardX/cardX-XXX
        UdevNotifier *dev_notifier_drm_subsystem = new UdevNotifier(QStringLiteral("drm"), this); // will be released upon our destruction
        connect(dev_notifier_drm_subsystem, &UdevNotifier::deviceChanged, this, [this] (QString device)
                {
                    qCWarning(SESSION) << QStringLiteral("Session '%1': display device '%2'").arg(configName,device);
                    QProcess::startDetached(QStringLiteral("lxqt-config-monitor"), QStringList(QStringLiteral("-l")));
                });
#endif
    }

    if (lockScreenManager->startup(settings.value(QLatin1String("lock_screen_before_power_actions"), true).toBool()
                , settings.value(QLatin1String("power_actions_after_lock_delay"), 0).toInt()))
        qCDebug(SESSION) << "LockScreenManager started successfully";
    else
        qCWarning(SESSION) << "LockScreenManager couldn't start";

    // launch module manager and autostart apps
    modman->startup(settings);

#ifdef HAVE_SYSTEMD
    sd_notify(0, "READY=1");
#endif

    return true;
}

void SessionApplication::mergeXrdb(const char* content, int len)
{
    qCDebug(SESSION) << "xrdb:" << content;
    QProcess xrdb;
    xrdb.setProgram(QSL("xrdb"));
    xrdb.setArguments(QStringList(QSL("-merge -")));
    xrdb.start();
    xrdb.write(content, len);
    xrdb.closeWriteChannel();
    xrdb.waitForFinished();
}

void SessionApplication::loadEnvironmentSettings(LXQt::Settings& settings)
{
    // first - set some user defined environment variables (like TERM...)
    bool isWayland(QGuiApplication::platformName() == QL1S("wayland"));
    static const QLatin1String QtScaleKey("QT_SCALE_FACTOR");
    static const QLatin1String GdkScaleKey("GDK_SCALE");
    settings.beginGroup(QSL("Environment"));
    QByteArray envVal;
    const QStringList keys = settings.childKeys();
    for(const QString& i : keys)
    {
        if (isWayland && (i == QtScaleKey || i == GdkScaleKey))
            continue; // scaling is done by the Wayland compositor
        envVal = settings.value(i).toByteArray();
        lxqt_setenv(i.toLocal8Bit().constData(), envVal);
    }
    settings.endGroup();
}

// FIXME: how to set keyboard layout in Wayland?
void SessionApplication::setxkbmap(QString layout, QString variant, QString model, QStringList options) {
  QStringList args;
  if(!model.isEmpty()) {
    args << QStringLiteral("-model");
    args << model;
  }
  if(!layout.isEmpty()) {
    args << QStringLiteral("-layout");
    args << layout;

    if(!variant.isEmpty()) {
      args << QStringLiteral("-variant");
      args << variant;
    }
  }
  if(!options.isEmpty()) {
    for(const QString& option : std::as_const(options)) {
      args << QStringLiteral("-option");
      args << option;
    }
  }
  // execute the command line
  if (!args.isEmpty())
      QProcess::startDetached(QStringLiteral("setxkbmap"), args);
}

void SessionApplication::loadKeyboardSettings(LXQt::Settings& settings)
{
    qCDebug(SESSION) << settings.fileName();
    settings.beginGroup(QSL("Keyboard"));
    XKeyboardControl values;
    /* Keyboard settings */
    unsigned int delay = 0;
    unsigned int interval = 0;
    if (auto x11NativeInterface = qGuiApp->nativeInterface<QNativeInterface::QX11Application>()) {
        if (Display* dpy = x11NativeInterface->display()) {
            if(XkbGetAutoRepeatRate(dpy, XkbUseCoreKbd, (unsigned int*) &delay, (unsigned int*) &interval))
            {
                delay = settings.value(QSL("delay"), delay).toUInt();
                interval = settings.value(QSL("interval"), interval).toUInt();
                XkbSetAutoRepeatRate(dpy, XkbUseCoreKbd, delay, interval);
            }

            // turn on/off keyboard beep
            bool beep = settings.value(QSL("beep")).toBool();
            values.bell_percent = beep ? -1 : 0;
            XChangeKeyboardControl(dpy, KBBellPercent, &values);
        }
    }

    // turn on numlock as needed
    if(settings.value(QSL("numlock")).toBool())
        enableNumlock();

    // keyboard layout support using setxkbmap
    QString layout = settings.value(QSL("layout")).toString();
    QString variant = settings.value(QSL("variant")).toString();
    QString model = settings.value(QSL("model")).toString();
    QStringList options = settings.value(QSL("options")).toStringList();
    setxkbmap(layout, variant, model, options);

    settings.endGroup();
}

void SessionApplication::loadMouseSettings(LXQt::Settings& settings)
{
    settings.beginGroup(QSL("Mouse"));

    // mouse cursor (does this work?)
    QString cursorTheme = settings.value(QSL("cursor_theme")).toString();
    int cursorSize = settings.value(QSL("cursor_size")).toInt();
    QByteArray buf;
    if(!cursorTheme.isEmpty()) {
        buf += QBAL("Xcursor.theme:");
        buf += cursorTheme.toLocal8Bit();
        buf += QBAL("\n");
    }
    if(cursorSize > 0) {
        buf += QBAL("Xcursor.size:");
        buf += QByteArray::number(cursorSize);
        buf += QBAL("\n");
    }
    if(!buf.isEmpty()) {
        buf += QBAL("Xcursor.theme_core:true\n");
        mergeXrdb(buf.constData(), buf.length());
    }

    // other mouse settings
    int accel_factor = settings.value(QSL("accel_factor")).toInt();
    int accel_threshold = settings.value(QSL("accel_threshold")).toInt();
    if(accel_factor || accel_threshold) {
        if (auto x11NativeInterface = qGuiApp->nativeInterface<QNativeInterface::QX11Application>()) {
            if (Display* dpy = x11NativeInterface->display()) {
                XChangePointerControl(dpy, accel_factor != 0, accel_threshold != 0, accel_factor, 10, accel_threshold);
            }
        }
    }

    // left handed mouse?
    bool left_handed = settings.value(QSL("left_handed"), false).toBool();
    setLeftHandedMouse(left_handed);

    settings.endGroup();
}

# if 0
// already deprecated by direct fontconfig support of lxqt-config

void SessionApplication::loadFontSettings(LXQt::Settings& settings)
{
    // set some Xft config values, such as antialiasing & subpixel
    // may call mergeXrdb() to do it. (will this work?)
    // font settings of gtk+ programs are controlled by gtkrc and settings.ini files.
    settings.beginGroup("Font");
    QByteArray buf;
    bool antialias = settings.value("antialias", true).toBool();
    buf += "Xft.antialias:";
    buf += antialias ? "true" : "false";
    buf += '\n';

    buf += "Xft.rgba:";
    buf += settings.value("subpixel", "none").toByteArray();
    buf += '\n';

    bool hinting = settings.value("hinting", true).toBool();
    buf += "Xft.hinting:";
    buf += hinting ? "true" : "false";
    buf += '\n';

    buf += "Xft.hintstyle:hint";
    buf += settings.value("hint_style", "none").toByteArray();
    buf += '\n';

    int dpi = settings.value("dpi", 96).toInt();
    buf += "Xft.dpi:";
    buf += QString("%1").arg(dpi);
    buf += '\n';

    mergeXrdb(buf.constData(), buf.length());
    settings.endGroup();
}
#endif

/* This function is taken from Gnome's control-center 2.6.0.3 (gnome-settings-mouse.c) and was modified*/
#define DEFAULT_PTR_MAP_SIZE 128
void SessionApplication::setLeftHandedMouse(bool mouse_left_handed)
{
    unsigned char *buttons = nullptr;
    unsigned char *more_buttons = nullptr;
    int n_buttons = 0;
    int i = 0;
    int idx_1 = 0, idx_3 = 1;

    if (auto x11NativeInterface = qGuiApp->nativeInterface<QNativeInterface::QX11Application>()) {
        if (Display* dpy = x11NativeInterface->display()) {
            buttons = (unsigned char*)malloc(DEFAULT_PTR_MAP_SIZE);
            if (!buttons)
            {
                return;
            }
            n_buttons = XGetPointerMapping(dpy, buttons, DEFAULT_PTR_MAP_SIZE);
            if (n_buttons > DEFAULT_PTR_MAP_SIZE)
            {
                more_buttons = (unsigned char*)realloc(buttons, n_buttons);
                if (!more_buttons)
                {
                    free(buttons);
                    return;
                }
                buttons = more_buttons;
                n_buttons = XGetPointerMapping(dpy, buttons, n_buttons);
            }

            for (i = 0; i < n_buttons; i++)
            {
                if (buttons[i] == 1)
                    idx_1 = i;
                else if (buttons[i] == ((n_buttons < 3) ? 2 : 3))
                    idx_3 = i;
            }

            if ((mouse_left_handed && idx_1 < idx_3) ||
                (!mouse_left_handed && idx_1 > idx_3))
            {
                buttons[idx_1] = ((n_buttons < 3) ? 2 : 3);
                buttons[idx_3] = 1;
                XSetPointerMapping(dpy, buttons, n_buttons);
            }
            free(buttons);
        }
    }
}

bool SessionApplication::updateDBusEnvironment()
{
    qCDebug(SESSION) << "Updating DBus activation environment:";
    QProcess p;
    p.setProgram(QStringLiteral("dbus-update-activation-environment"));
    p.setArguments(QStringList(QStringLiteral("--all")));
    p.start();
    if (!p.waitForStarted(2000)) {
        qCWarning(SESSION, "Failed to start dbus-update-activation-environment. It is expected to be in the PATH");
        return false;
    }
    if (!p.waitForFinished(5000) || p.exitStatus() != QProcess::NormalExit) {
        qCWarning(SESSION, "dbus-updatee-activation-environment failed: %s", qUtf8Printable(p.errorString()));
        return false;
    }
    if (p.exitCode() != 0) {
        qCWarning(SESSION, "dbus-updatee-activation-environment failed: %s", p.readAllStandardError().constData());
        return false;
    }
    return true;
}
