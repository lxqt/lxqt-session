/* BEGIN_COMMON_COPYRIGHT_HEADER
 * (c)LGPL2+
 *
 * LXQt - a lightweight, Qt based, desktop toolset
 * https://lxqt.org/
 *
 * Copyright: 2010-2013 Razor team
              2014-2018 LXQt team
 * Authors:
 *   Petr Vanek <petr@scribus.info>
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

#include "sessionapplication.h"

#ifdef WITH_SYSTEMD_BOOT
#include "systemdboot.h"
#include <QCoreApplication>
#include <QSocketNotifier>
#include <csignal>
#include <cstdio>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <LXQt/Globals>

#include <QCommandLineParser>

#ifdef WITH_SYSTEMD_BOOT
namespace {

int sigFd[2] = {-1, -1};
bool stopRequested = false;

void unixSignalHandler(int sig)
{
    if (sigFd[0] != -1) {
        const char byte = static_cast<char>(sig);
        const ssize_t ignored = ::write(sigFd[0], &byte, sizeof(byte));
        Q_UNUSED(ignored);
    }
}

void cleanupSignalHandlers()
{
    struct sigaction sa{};
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);

    if (sigFd[0] != -1) {
        ::close(sigFd[0]);
        sigFd[0] = -1;
    }
    if (sigFd[1] != -1) {
        ::close(sigFd[1]);
        sigFd[1] = -1;
    }
    stopRequested = false;
}

void setupSignalHandlers(SystemdBoot &boot, QObject *parent)
{
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sigFd) != 0) {
        return;
    }

    stopRequested = false;
    auto *notifier = new QSocketNotifier(sigFd[1], QSocketNotifier::Read, parent);
    QObject::connect(notifier, &QSocketNotifier::activated, &boot, [&boot, notifier]() {
        notifier->setEnabled(false);
        char sig = 0;
        while (::read(sigFd[1], &sig, sizeof(sig)) > 0) {
            if (!stopRequested) {
                stopRequested = true;
                boot.stop();
            } else {
                // Force immediate exit on repeated termination signal so any
                // queued QCoreApplication::quit() timer cannot overwrite the exit code.
                std::fflush(nullptr);
                cleanupSignalHandlers();
                ::_exit(128 + static_cast<unsigned char>(sig));
            }
        }
        notifier->setEnabled(true);
    });

    struct sigaction sa{};
    sa.sa_handler = unixSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);

}

} // namespace
#endif

/**
* @file main.cpp
* @author Christopher "VdoP" Regali
* @brief just starts the sub-apps and in future maybe saves the windowstates

lxqt-session can be called as is (without any argument) - it will start
"failback" session (sessionf.conf). When there will be used -c foo argument
lxqt-session -c foo
it will use foo.conf. Currently there are launchers for windowmanagers:
session-openbox.conf
session-eggwm.conf
*/

/**
* @brief our main function doing the loading
*/
int main(int argc, char **argv)
{
#ifdef WITH_SYSTEMD_BOOT
    // Avoid recursion when already running inside lxqt-session.service
    if (!qEnvironmentVariableIsSet("LXQT_SESSION_SYSTEMD_MANAGED")) {
        QCoreApplication coreApp(argc, argv);

        QCommandLineParser parser;
        const QCommandLineOption config_opt{{QSL("c"), QSL("config")}, QString(), QSL("file")};
        const QCommandLineOption wm_opt{{QSL("w"), QSL("window-manager")}, QString(), QSL("file")};
        parser.addOptions({config_opt, wm_opt});

        // Only proceed with systemd boot if all arguments are recognized;
        // otherwise fall through to SessionApplication where parser.process()
        // handles unknown options, help/version flags, or GUI-specific arguments.
        if (parser.parse(coreApp.arguments()) && parser.positionalArguments().isEmpty()) {
            SystemdBoot::Options bootOpts;
            if (parser.isSet(config_opt)) {
                bootOpts.hasConfig = true;
                bootOpts.configName = parser.value(config_opt);
            }
            if (parser.isSet(wm_opt)) {
                bootOpts.hasWindowManager = true;
                bootOpts.windowManager = parser.value(wm_opt);
            }

            SystemdBoot boot(bootOpts);
            if (boot.start()) {
                setupSignalHandlers(boot, &coreApp);
                const int exitCode = coreApp.exec();
                cleanupSignalHandlers();
                return exitCode;
            }
        }
        // Fallback to direct startup if systemd user session is unavailable
    }
#endif

    SessionApplication app(argc, argv);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("LXQt Session"));
    const QString VERINFO = QStringLiteral(LXQT_SESSION_VERSION
                                           "\nliblxqt   " LXQT_VERSION
                                           "\nQt        " QT_VERSION_STR);
    app.setApplicationVersion(VERINFO);
    const QCommandLineOption config_opt{{QSL("c"), QSL("config")}, SessionApplication::tr("Configuration file path."), SessionApplication::tr("file")};
    const QCommandLineOption wm_opt{{QSL("w"), QSL("window-manager")}, SessionApplication::tr("Window manager to use."), SessionApplication::tr("file")};
    const auto version_opt = parser.addVersionOption();
    const auto help_opt = parser.addHelpOption();
    parser.addOptions({config_opt, wm_opt});
    parser.process(app);

    app.setConfigName(parser.value(config_opt));
    app.setWindowManager(parser.value(wm_opt));

    app.setQuitOnLastWindowClosed(false);
    return app.exec();
}
