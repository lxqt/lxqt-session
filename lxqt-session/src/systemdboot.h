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

#ifndef SYSTEMDBOOT_H
#define SYSTEMDBOOT_H

#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

class SystemdBoot : public QObject
{
    Q_OBJECT
public:
    struct Options {
        QString targetUnit = QStringLiteral("lxqt-session.target");
        QString configName;
        QString windowManager;
        bool hasConfig = false;
        bool hasWindowManager = false;
    };

    explicit SystemdBoot(QObject *parent = nullptr);
    explicit SystemdBoot(const Options &options, QObject *parent = nullptr);

    bool start();
    void stop(bool scheduleQuit = true);

signals:
    void previousSessionStopped();

private slots:
    void onJobRemoved(uint id, const QDBusObjectPath &job, const QString &unit, const QString &result);
    void onUnitRemoved(const QString &unit, const QDBusObjectPath &path);

private:
    Options m_options;
    QDBusConnection m_bus{QDBusConnection::sessionBus()};
    QStringList m_exportedKeys;
    bool m_starting = false;
    bool m_stopped = false;
};

#endif // SYSTEMDBOOT_H
