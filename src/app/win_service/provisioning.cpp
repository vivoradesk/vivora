// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_WINDOWS

#include "app/win_service/provisioning.h"

#include "common/crypto/access_password.h"
#include "common/crypto/host_identity.h"
#include "common/utils/log.h"
#include "common/utils/peer_code.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

namespace vivora::win {

namespace {

constexpr const char* TAG = "Provision";

std::string narrow(const wchar_t* s, size_t n) {
    const int len = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0,
                                        nullptr, nullptr);
    std::string out(len > 0 ? len : 0, '\0');
    if (len > 0)
        WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(n), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring widen(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

bool set_string(HKEY key, const wchar_t* name, const std::string& value) {
    const std::wstring w = widen(value);
    return RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(w.c_str()),
                          static_cast<DWORD>((w.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

} // namespace

bool publish_machine_info(const crypto::KeyPair& id) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kMachineInfoKey, 0, nullptr, 0,
                        KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        log::warn(TAG, "Cannot open HKLM\\%ls (%lu)", kMachineInfoKey, GetLastError());
        return false;
    }
    const std::string code = peer_code::encode(id.public_key);
    const bool ok = set_string(key, L"PeerCode", code)
                 && set_string(key, L"PublicKey", crypto::hex_encode(id.public_key, 32));
    RegCloseKey(key);
    if (ok) log::info(TAG, "Machine peer code %s published", code.c_str());
    return ok;
}

bool consume_provisioned_password(const crypto::KeyPair& id, const std::string& psk_path) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kProvisioningKey, 0,
                      KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
        return false;   // nothing provisioned: the usual case

    DWORD type = 0, size = 0;
    if (RegQueryValueExW(key, L"AccessPassword", nullptr, &type, nullptr, &size) != ERROR_SUCCESS
        || type != REG_SZ) {
        RegCloseKey(key);
        return false;
    }
    std::wstring buf(size / sizeof(wchar_t) + 1, L'\0');
    size = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    RegQueryValueExW(key, L"AccessPassword", nullptr, &type,
                     reinterpret_cast<BYTE*>(buf.data()), &size);
    std::string pw = narrow(buf.c_str(), wcsnlen(buf.c_str(), buf.size()));
    SecureZeroMemory(buf.data(), buf.size() * sizeof(wchar_t));

    bool stored = false;
    bool drop   = true;   // delete the value afterwards
    if (pw.size() < crypto::MIN_ACCESS_PASSWORD_LEN) {
        log::error(TAG, "Provisioned access password is shorter than %zu characters; ignored",
                   crypto::MIN_ACCESS_PASSWORD_LEN);
    } else {
        uint8_t psk[crypto::ACCESS_PSK_SIZE];
        stored = crypto::derive_access_psk(pw, id.public_key, psk)
              && crypto::save_access_psk(psk_path, id.public_key, psk);
        SecureZeroMemory(psk, sizeof(psk));
        if (stored) {
            log::info(TAG, "Access password from the installer stored");
        } else {
            // Disk or memory trouble: keep the value so the next start retries.
            log::error(TAG, "Could not store the access password from the installer");
            drop = false;
        }
    }
    std::fill(pw.begin(), pw.end(), '\0');

    // A stored password has done its job, and a refused one must not be
    // retried on every start.
    if (drop && RegDeleteValueW(key, L"AccessPassword") != ERROR_SUCCESS)
        log::warn(TAG, "Could not delete the provisioned password value (%lu)", GetLastError());
    RegCloseKey(key);
    return stored;
}

bool publish_access_password_state(bool on) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kMachineInfoKey, 0, nullptr, 0,
                        KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        log::warn(TAG, "Cannot open HKLM\\%ls (%lu)", kMachineInfoKey, GetLastError());
        return false;
    }
    const DWORD v = on ? 1 : 0;
    const bool ok = RegSetValueExW(key, L"AccessPassword", 0, REG_DWORD,
                                   reinterpret_cast<const BYTE*>(&v), sizeof(v)) == ERROR_SUCCESS;
    RegCloseKey(key);
    return ok;
}

int read_machine_access_password() {
    DWORD v = 0;
    DWORD size = sizeof(v);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kMachineInfoKey, L"AccessPassword",
                     RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &v, &size) != ERROR_SUCCESS)
        return -1;
    return v ? 1 : 0;
}

namespace {

std::string read_machine_string(const wchar_t* name) {
    wchar_t buf[128] = {};
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kMachineInfoKey, name,
                     RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, buf, &size) != ERROR_SUCCESS)
        return {};
    return narrow(buf, wcsnlen(buf, 128));
}

} // namespace

std::string read_machine_peer_code() { return read_machine_string(L"PeerCode"); }

std::string read_machine_public_key() { return read_machine_string(L"PublicKey"); }

} // namespace vivora::win

#endif // VIVORA_WINDOWS
