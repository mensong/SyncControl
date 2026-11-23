#include "helper/HelperServiceControl.h"

#include <Windows.h>

#include <vector>

#include "core/Logger.h"

namespace synccontrol {
namespace {

constexpr wchar_t kServiceName[] = L"SyncControlHelper";
constexpr wchar_t kServiceDisplayName[] = L"SyncControl Session Helper";

std::wstring coreExecutablePath() {
    wchar_t buffer[MAX_PATH]{};
    const DWORD size = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    if (size == 0 || size >= MAX_PATH) {
        return {};
    }
    return std::wstring(buffer, size);
}

// Stops the service and waits (up to 15 s) for STOPPED. Deleting a service
// mid-stop leaves it in MARKED_FOR_DELETE limbo until the process exits, so
// anything that deletes must wait for the stop first.
void stopServiceAndWait(SC_HANDLE service) {
    SERVICE_STATUS status{};
    if (!QueryServiceStatus(service, &status) ||
        status.dwCurrentState == SERVICE_STOPPED) {
        return;
    }
    ControlService(service, SERVICE_CONTROL_STOP, &status);
    for (int waitedMs = 0; waitedMs < 15000; waitedMs += 100) {
        if (!QueryServiceStatus(service, &status) ||
            status.dwCurrentState == SERVICE_STOPPED) {
            return;
        }
        Sleep(100);
    }
}

// The registration stores the full command line ("exe path" --service);
// compare only the executable part, case-insensitively, honoring quoting.
bool imagePathsMatch(const wchar_t* registered, const std::wstring& current) {
    std::wstring image = registered ? registered : L"";
    if (!image.empty() && image.front() == L'"') {
        const size_t closing = image.find(L'"', 1);
        image = closing == std::wstring::npos
                    ? image.substr(1)
                    : image.substr(1, closing - 1);
    } else {
        const size_t space = image.find(L' ');
        if (space != std::wstring::npos) {
            image = image.substr(0, space);
        }
    }
    std::wstring expected = current;
    CharLowerBuffW(image.data(), static_cast<DWORD>(image.size()));
    CharLowerBuffW(expected.data(), static_cast<DWORD>(expected.size()));
    return image == expected;
}

// A registration left over from an earlier install can point at an old
// executable location: with the old file gone StartService fails outright,
// and with it still on disk the old binary would run silently. Correct the
// image path before starting; a running service is stopped first because it
// was started from the old image.
bool correctImagePath(SC_HANDLE service, const std::wstring& path,
                      std::string& error) {
    DWORD needed = 0;
    if (QueryServiceConfigW(service, nullptr, 0, &needed) || needed == 0) {
        return true;  // cannot inspect; starting will surface any problem
    }
    std::vector<BYTE> buffer(needed);
    auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data());
    if (!QueryServiceConfigW(service, config, needed, &needed)) {
        return true;
    }
    if (imagePathsMatch(config->lpBinaryPathName, path)) {
        return true;
    }
    stopServiceAndWait(service);
    const std::wstring commandLine = L"\"" + path + L"\" --service";
    if (!ChangeServiceConfigW(service, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE,
                              SERVICE_NO_CHANGE, commandLine.c_str(), nullptr,
                              nullptr, nullptr, nullptr, nullptr, nullptr)) {
        error = "ChangeServiceConfig failed: " + std::to_string(GetLastError());
        return false;
    }
    Logger::write("helper: service image path updated to the current executable");
    return true;
}

}  // namespace

bool HelperServiceControl::install(std::string& error) {
    const std::wstring path = coreExecutablePath();
    if (path.empty()) {
        error = "cannot resolve core executable path";
        return false;
    }

    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (manager == nullptr) {
        error = "OpenSCManager failed (need administrator): " +
                std::to_string(GetLastError());
        return false;
    }

    // Own service so the SCM lifecycle stays simple. The service process exits
    // on stop; the session helper it spawns is a child and dies with it.
    const std::wstring commandLine = L"\"" + path + L"\" --service";
    const DWORD desiredAccess = SERVICE_START | SERVICE_STOP | DELETE |
                                SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG |
                                SERVICE_CHANGE_CONFIG;
    const auto createService = [&]() -> SC_HANDLE {
        SC_HANDLE created = CreateServiceW(
            manager, kServiceName, kServiceDisplayName, desiredAccess,
            SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
            commandLine.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
        if (created != nullptr) {
            return created;
        }
        if (GetLastError() == ERROR_SERVICE_EXISTS) {
            // Already installed: reopen with the rights needed to inspect,
            // reconfigure and start it.
            return OpenServiceW(manager, kServiceName, desiredAccess);
        }
        return nullptr;
    };

    SC_HANDLE service = createService();
    if (service == nullptr) {
        error = "CreateService/OpenService failed: " + std::to_string(GetLastError());
        CloseServiceHandle(manager);
        return false;
    }

    if (!correctImagePath(service, path, error)) {
        CloseServiceHandle(service);
        CloseServiceHandle(manager);
        return false;
    }

    // Install must leave the helper running; a stopped service means no
    // secure-desktop injection at all. If starting fails, rebuild the
    // registration from scratch once and start again: a single retry, so a
    // persistent failure cannot loop here forever.
    SERVICE_STATUS status{};
    bool running = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            Logger::write("helper: start failed, reinstalling once");
            stopServiceAndWait(service);
            DeleteService(service);
            CloseServiceHandle(service);
            service = createService();
            if (service == nullptr) {
                error = "CreateService/OpenService failed: " +
                        std::to_string(GetLastError());
                break;
            }
        }
        if (QueryServiceStatus(service, &status) &&
            status.dwCurrentState == SERVICE_RUNNING) {
            running = true;
            break;
        }
        if (StartServiceW(service, 0, nullptr)) {
            // Give the SCM time to reach RUNNING so a status query right after
            // install reflects reality.
            for (int waitedMs = 0; waitedMs < 4000; waitedMs += 100) {
                if (!QueryServiceStatus(service, &status)) {
                    break;
                }
                if (status.dwCurrentState == SERVICE_RUNNING) {
                    running = true;
                    break;
                }
                if (status.dwCurrentState == SERVICE_STOPPED) {
                    break;
                }
                Sleep(100);
            }
            if (running) {
                break;
            }
            error = "service stopped during start (check core.log)";
        } else {
            const DWORD lastError = GetLastError();
            if (lastError == ERROR_SERVICE_ALREADY_RUNNING) {
                running = true;
                break;
            }
            error = "StartService failed: " + std::to_string(lastError);
        }
        if (attempt == 0) {
            error.clear();  // the retry attempt sets its own error on failure
        }
    }
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    if (!running) {
        return false;
    }
    Logger::write("helper: service installed and running");
    return true;
}

bool HelperServiceControl::uninstall(std::string& error) {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        error = "OpenSCManager failed: " + std::to_string(GetLastError());
        return false;
    }
    const SC_HANDLE service = OpenServiceW(
        manager, kServiceName, DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (service == nullptr) {
        const DWORD lastError = GetLastError();
        CloseServiceHandle(manager);
        if (lastError == ERROR_SERVICE_DOES_NOT_EXIST) {
            return true;
        }
        error = "OpenService failed: " + std::to_string(lastError);
        return false;
    }

    // Wait for the service to actually reach STOPPED before deleting; a
    // delete issued mid-stop leaves the service in MARKED_FOR_DELETE limbo
    // until the process exits.
    stopServiceAndWait(service);
    const BOOL deleted = DeleteService(service);
    const DWORD lastError = GetLastError();
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    if (!deleted && lastError != ERROR_SERVICE_MARKED_FOR_DELETE) {
        error = "DeleteService failed: " + std::to_string(lastError);
        return false;
    }
    Logger::write("helper: service uninstalled");
    return true;
}

bool HelperServiceControl::uninstallForStop() {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        return false;
    }
    const SC_HANDLE service = OpenServiceW(
        manager, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS);
    CloseServiceHandle(manager);
    if (service == nullptr) {
        return true;  // not installed: nothing to stop
    }
    stopServiceAndWait(service);
    CloseServiceHandle(service);
    Logger::write("helper: service stopped after core exit");
    return true;
}

bool HelperServiceControl::isInstalled() {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        return false;
    }
    const SC_HANDLE service = OpenServiceW(manager, kServiceName, SERVICE_QUERY_STATUS);
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    return service != nullptr;
}

bool HelperServiceControl::isRunning() {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        return false;
    }
    const SC_HANDLE service = OpenServiceW(manager, kServiceName, SERVICE_QUERY_STATUS);
    if (service == nullptr) {
        CloseServiceHandle(manager);
        return false;
    }
    SERVICE_STATUS status{};
    const bool running = QueryServiceStatus(service, &status) &&
                         status.dwCurrentState == SERVICE_RUNNING;
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    return running;
}

}  // namespace synccontrol
