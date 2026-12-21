// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Wake-on-LAN readiness on Windows (VIV-207).  Reading needs no rights:
// Get-NetAdapter, the "Wake on Magic Packet" advanced property, the list of
// devices allowed to wake the machine and the Fast Startup flag.  Turning
// Wake-on-LAN on needs an administrator, so fix() runs the same cmdlets in
// an elevated PowerShell (one UAC prompt).

#include "app/gui/wake_readiness.h"

#include "common/utils/log.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

namespace vivora::gui::wake_platform {

namespace {

// NDIS physical medium values.
constexpr int kMedium8023  = 14;   // wired Ethernet (incl. USB adapters)

const char* const kProbe = R"PS(
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$ErrorActionPreference = 'SilentlyContinue'
$r = @{}
$r.adapters = @(Get-NetAdapter -Physical | ForEach-Object {
  $wol = (Get-NetAdapterAdvancedProperty -Name $_.Name -RegistryKeyword '*WakeOnMagicPacket').RegistryValue
  @{ name = $_.Name; desc = $_.InterfaceDescription; media = [int]$_.NdisPhysicalMedium
     up = ($_.Status -eq 'Up'); wol = if ($wol) { [int]$wol[0] } else { -1 } }
})
$r.armed = @(powercfg /devicequery wake_armed)
$r.hiberboot = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Power').HiberbootEnabled
$r | ConvertTo-Json -Depth 4 -Compress
)PS";

const char* const kFix = R"PS(
$ErrorActionPreference = 'SilentlyContinue'
foreach ($a in Get-NetAdapter -Physical | Where-Object NdisPhysicalMedium -eq 14) {
  Set-NetAdapterAdvancedProperty -Name $a.Name -RegistryKeyword '*WakeOnMagicPacket' -RegistryValue 1 -NoRestart
  powercfg /deviceenablewake "$($a.InterfaceDescription)"
  Restart-NetAdapter -Name $a.Name
}
)PS";

QString encoded(const char* script) {
    // -EncodedCommand takes base64 of UTF-16LE: no quoting trouble at all.
    const QString s = QString::fromUtf8(script);
    const QByteArray utf16(reinterpret_cast<const char*>(s.utf16()), s.size() * 2);
    return QString::fromLatin1(utf16.toBase64());
}

} // namespace

QString program() { return QStringLiteral("powershell.exe"); }

QStringList arguments() {
    return {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
            QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
            QStringLiteral("-EncodedCommand"), encoded(kProbe)};
}

WakePlatformReport parse(const QByteArray& output, int exitCode) {
    WakePlatformReport r;
    const QJsonObject o = QJsonDocument::fromJson(output.trimmed()).object();
    if (exitCode != 0 || o.isEmpty()) {
        r.items.push_back({QStringLiteral("Network cards"), WakeCheckItem::Warn,
                           QStringLiteral("Couldn't read the network settings of this computer.")});
        return r;
    }
    QStringList armed;
    for (const QJsonValue& v : o.value("armed").toArray()) {
        const QString s = v.toString().trimmed();
        if (!s.isEmpty()) armed << s;
    }
    bool anyWired = false, anyFixable = false, anyWifi = false;
    for (const QJsonValue& v : o.value("adapters").toArray()) {
        const QJsonObject a = v.toObject();
        if (a.value("media").toInt() != kMedium8023) { anyWifi = true; continue; }
        anyWired = true;
        const QString desc = a.value("desc").toString();
        const int wol = a.value("wol").toInt(-1);
        const bool mayWake = armed.contains(desc, Qt::CaseInsensitive);
        WakeCheckItem i;
        i.title = desc;
        if (wol == 0 || !mayWake) {
            i.state = WakeCheckItem::Bad;
            QStringList off;
            if (wol == 0) off << QStringLiteral("\"Wake on Magic Packet\" is off");
            if (!mayWake) off << QStringLiteral("it isn't allowed to wake the computer");
            i.detail = off.join(QStringLiteral(", and ")) + QStringLiteral(".");
            i.detail[0] = i.detail[0].toUpper();
            anyFixable = true;
        } else if (wol < 0) {
            i.state = WakeCheckItem::Warn;
            i.detail = QStringLiteral("Allowed to wake the computer. Its driver doesn't say whether it "
                                      "reacts to a magic packet.");
        } else {
            i.state = WakeCheckItem::Ok;
            i.detail = QStringLiteral("Wakes the computer on a magic packet.");
        }
        if (!a.value("up").toBool())
            i.detail += QStringLiteral(" The cable is unplugged now.");
        r.items.push_back(i);
    }
    if (!anyWired) {
        r.items.push_back({QStringLiteral("Wired network"), WakeCheckItem::Bad,
                           anyWifi ? QStringLiteral("This computer is on Wi-Fi only. Waking over Wi-Fi rarely "
                                                    "works; connect it by cable.")
                                   : QStringLiteral("No wired network card found.")});
    }
    if (o.value("hiberboot").toInt() == 1) {
        r.items.push_back({QStringLiteral("Fast Startup"), WakeCheckItem::Warn,
                           QStringLiteral("On. Waking from sleep works; waking after \"Shut down\" often "
                                          "doesn't. Turn it off in Control Panel → Power Options → "
                                          "\"Choose what the power buttons do\" if you shut down rather "
                                          "than sleep.")});
    }
    r.canFix = anyFixable;
    r.fixLabel = QStringLiteral("Turn on Wake-on-LAN");
    return r;
}

bool fix() {
    const std::wstring params =
        (QStringLiteral("-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden "
                        "-EncodedCommand ") + encoded(kFix)).toStdWString();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = L"powershell.exe";
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        log::info("WakeReadiness", "Elevated fix not started (error %lu)", GetLastError());
        return false;
    }
    WaitForSingleObject(sei.hProcess, 60'000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    log::info("WakeReadiness", "Elevated fix finished (exit %lu)", code);
    return code == 0;
}

} // namespace vivora::gui::wake_platform
