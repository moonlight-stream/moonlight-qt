#pragma once

#include <QCoreApplication>
#include <QSettings>
#include <QTemporaryDir>

// Keeps the tests away from the settings of an installed Moonlight
class IsolatedSettings
{
public:
    IsolatedSettings()
    {
        QCoreApplication::setOrganizationName("Moonlight Tests");
        QCoreApplication::setOrganizationDomain("tests.invalid");
        QCoreApplication::setApplicationName("macgestures");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_Dir.path());
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, m_Dir.path());
    }

    bool isValid() const
    {
        return m_Dir.isValid() && QSettings().fileName().startsWith(m_Dir.path());
    }

private:
    QTemporaryDir m_Dir;
};
