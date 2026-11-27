#include "titanf2fs/f2fs_engine.hpp"
#ifdef _WIN32
#include "titanf2fs/winfsp_bridge.hpp"
#endif

#include <iostream>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <sstream>
#include <memory>
#include <algorithm>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winsvc.h>
#include <sddl.h>
#endif

namespace titanf2fs {

constexpr const wchar_t* SERVICE_NAME  = L"TitanF2FS";
constexpr const wchar_t* DISPLAY_NAME  = L"TitanF2FS Flash-Friendly Storage Daemon";
constexpr const wchar_t* PIPE_NAME     = L"\\\\.\\pipe\\titanf2fs_ipc";
constexpr uint64_t F2FS_IPC_MAGIC      = 0x4632465349504331ULL; // "F2FSIPC1"
constexpr uint32_t MAX_IPC_PAYLOAD_LEN = 1048576U; // 1 MiB cap

inline std::string JsonEscape(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

struct MountedEntry {
    std::string driveLetter;
    std::string devPath;
    std::string volumeLabel;
    std::shared_ptr<F2fsEngine> engine;
#ifdef _WIN32
    std::shared_ptr<WinFspMountSession> session;
#endif
};

class TitanF2fsDaemon {
public:
    static TitanF2fsDaemon& Get() {
        static TitanF2fsDaemon instance;
        return instance;
    }

    bool Start() {
        if (running_.exchange(true)) return true;

        std::cout << "========================================================================\n";
        std::cout << "        TitanF2FS Windows NT Subsystem Service Daemon                   \n";
        std::cout << "========================================================================\n";
        std::cout << "[TitanF2FS Daemon] Initializing F2FS filesystem subsystem...\n";

#ifdef _WIN32
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stopEvent_) {
            running_ = false;
            return false;
        }

        auto& fsp = WinFspApi::Get();
        if (fsp.isAvailable()) {
            std::cout << "[TitanF2FS Daemon] WinFsp dynamic engine loaded successfully.\n";
        } else {
            std::cerr << "[TitanF2FS Daemon] Warning: WinFsp dynamic library not found. Userland drive letter mounting will be disabled.\n";
        }
#endif

        ipcThread_ = std::thread(&TitanF2fsDaemon::IpcLoop, this);
        scrubThread_ = std::thread(&TitanF2fsDaemon::ScrubLoop, this);

        std::cout << "[TitanF2FS Daemon] Service started. Listening on Named Pipe: \\\\.\\pipe\\titanf2fs_ipc\n";
        return true;
    }

    void Stop() {
        if (!running_.exchange(false)) return;

        std::cout << "[TitanF2FS Daemon] Stopping service daemon and unmounting volumes...\n";

#ifdef _WIN32
        if (stopEvent_) {
            SetEvent(stopEvent_);
        }
#endif
        stopCv_.notify_all();

        if (ipcThread_.joinable()) ipcThread_.join();
        if (scrubThread_.joinable()) scrubThread_.join();

        {
            std::lock_guard<std::mutex> lock(mountMutex_);
            for (auto& m : mounts_) {
#ifdef _WIN32
                if (m.session) m.session->unmount();
#endif
                if (m.engine) m.engine->Close();
            }
            mounts_.clear();
        }

#ifdef _WIN32
        if (stopEvent_) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
#endif

        std::cout << "[TitanF2FS Daemon] Service stopped cleanly.\n";
    }

private:
    TitanF2fsDaemon() = default;
    ~TitanF2fsDaemon() { Stop(); }

#ifdef _WIN32
    static bool ReadPipeExact(HANDLE hPipe, HANDLE stopEvent, void* buf, size_t len) {
        auto* dst = static_cast<uint8_t*>(buf);
        size_t total = 0;
        HANDLE ioEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ioEvt) return false;

        bool ok = true;
        while (total < len) {
            ResetEvent(ioEvt);
            OVERLAPPED ov{};
            ov.hEvent = ioEvt;
            DWORD chunk = 0;
            DWORD toRead = static_cast<DWORD>(len - total);
            if (!ReadFile(hPipe, dst + total, toRead, &chunk, &ov)) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE handles[2] = { stopEvent, ioEvt };
                    DWORD w = WaitForMultipleObjects(2, handles, FALSE, 5000);
                    if (w != WAIT_OBJECT_0 + 1 || !GetOverlappedResult(hPipe, &ov, &chunk, FALSE) || chunk == 0) {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                        ok = false;
                        break;
                    }
                } else {
                    ok = false;
                    break;
                }
            } else if (chunk == 0) {
                ok = false;
                break;
            }
            total += chunk;
        }
        CloseHandle(ioEvt);
        return ok;
    }

    static bool WritePipeExact(HANDLE hPipe, HANDLE stopEvent, const void* buf, size_t len) {
        const auto* src = static_cast<const uint8_t*>(buf);
        size_t total = 0;
        HANDLE ioEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ioEvt) return false;

        bool ok = true;
        while (total < len) {
            ResetEvent(ioEvt);
            OVERLAPPED ov{};
            ov.hEvent = ioEvt;
            DWORD chunk = 0;
            DWORD toWrite = static_cast<DWORD>(len - total);
            if (!WriteFile(hPipe, src + total, toWrite, &chunk, &ov)) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE handles[2] = { stopEvent, ioEvt };
                    DWORD w = WaitForMultipleObjects(2, handles, FALSE, 5000);
                    if (w != WAIT_OBJECT_0 + 1 || !GetOverlappedResult(hPipe, &ov, &chunk, FALSE) || chunk == 0) {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                        ok = false;
                        break;
                    }
                } else {
                    ok = false;
                    break;
                }
            } else if (chunk == 0) {
                ok = false;
                break;
            }
            total += chunk;
        }
        CloseHandle(ioEvt);
        return ok;
    }

    void HandlePipeClient(HANDLE hPipe) {
#pragma pack(push, 1)
        struct IpcHeader {
            uint64_t magic;
            uint32_t command;
            uint32_t payloadLen;
        };
        struct IpcResponseHeader {
            uint64_t magic;
            uint32_t status;
            uint32_t payloadLen;
        };
#pragma pack(pop)

        IpcHeader reqHdr{};
        if (!ReadPipeExact(hPipe, stopEvent_, &reqHdr, sizeof(reqHdr))) {
            return;
        }

        if (reqHdr.magic != F2FS_IPC_MAGIC) {
            return;
        }

        std::string respStr;
        uint32_t status = 0;

        if (reqHdr.payloadLen > MAX_IPC_PAYLOAD_LEN) {
            status = 413;
            respStr = "{\"error\":\"Payload exceeds 1 MiB limit\"}";
        } else {
            std::string payload;
            bool payloadOk = true;
            if (reqHdr.payloadLen > 0) {
                payload.resize(reqHdr.payloadLen);
                payloadOk = ReadPipeExact(hPipe, stopEvent_, payload.data(), reqHdr.payloadLen);
            }

            if (!payloadOk) {
                status = 400;
                respStr = "{\"error\":\"Truncated IPC payload\"}";
            } else {
                switch (reqHdr.command) {
                    case 1: { // Probe
                        respStr = "{\"service\":\"TitanF2FS\",\"version\":\"1.0.0\",\"status\":\"ready\"}";
                        break;
                    }
                    case 2: { // Mount
                        std::istringstream iss(payload);
                        std::string dev, drive, labelArg;
                        iss >> dev >> drive >> labelArg;

                        if (dev.empty() || drive.empty()) {
                            status = 1;
                            respStr = "{\"error\":\"Invalid mount arguments\"}";
                            break;
                        }

                        std::lock_guard<std::mutex> lock(mountMutex_);
                        auto dup = std::find_if(mounts_.begin(), mounts_.end(), [&](const MountedEntry& e) {
                            return e.driveLetter == drive;
                        });
                        if (dup != mounts_.end()) {
                            status = 2;
                            respStr = "{\"error\":\"Drive letter already mounted\"}";
                            break;
                        }

                        auto engine = std::make_shared<F2fsEngine>();
                        if (!engine->Open(dev, true)) {
                            status = 3;
                            respStr = "{\"error\":\"Failed to open F2FS volume at " + JsonEscape(dev) + "\"}";
                            break;
                        }

                        std::string effLabel = labelArg.empty() ? engine->VolumeLabel() : labelArg;
                        auto session = std::make_shared<WinFspMountSession>();
                        if (!session->mount(engine, drive, Utf8ToWide(effLabel), true)) {
                            engine->Close();
                            status = 4;
                            respStr = "{\"error\":\"WinFsp mount failed for drive " + JsonEscape(drive) + "\"}";
                            break;
                        }

                        MountedEntry me;
                        me.devPath = dev;
                        me.driveLetter = drive;
                        me.volumeLabel = effLabel;
                        me.engine = engine;
                        me.session = session;
                        mounts_.push_back(std::move(me));
                        respStr = "{\"status\":\"mounted\",\"drive\":\"" + JsonEscape(drive) +
                                  "\",\"label\":\"" + JsonEscape(effLabel) + "\"}";
                        break;
                    }
                    case 3: { // Unmount
                        std::string drive = payload;
                        while (!drive.empty() && (drive.back() == ' ' || drive.back() == '\r' || drive.back() == '\n')) drive.pop_back();

                        std::lock_guard<std::mutex> lock(mountMutex_);
                        auto it = std::find_if(mounts_.begin(), mounts_.end(), [&](const MountedEntry& e) {
                            return e.driveLetter == drive;
                        });
                        if (it != mounts_.end()) {
                            if (it->session) it->session->unmount();
                            if (it->engine) it->engine->Close();
                            mounts_.erase(it);
                            respStr = "{\"status\":\"unmounted\",\"drive\":\"" + JsonEscape(drive) + "\"}";
                        } else {
                            status = 1;
                            respStr = "{\"error\":\"Mount not found\"}";
                        }
                        break;
                    }
                    case 4: { // Scrub
                        std::lock_guard<std::mutex> lock(mountMutex_);
                        if (mounts_.empty()) {
                            respStr = "{\"status\":\"idle\",\"message\":\"No mounted F2FS volumes\"}";
                        } else {
                            F2fsScrubReport rep{};
                            mounts_.front().engine->CheckAndScrub(rep);
                            std::ostringstream oss;
                            oss << "{\"clean\":" << (rep.isClean ? "true" : "false")
                                << ",\"scannedBlocks\":" << rep.scannedBlocks
                                << ",\"errors\":" << rep.errorsDetected << "}";
                            respStr = oss.str();
                        }
                        break;
                    }
                    case 6: { // Status
                        std::lock_guard<std::mutex> lock(mountMutex_);
                        respStr = "{\"service\":\"TitanF2FS\",\"status\":\"running\",\"mountCount\":" +
                                  std::to_string(mounts_.size()) + "}";
                        break;
                    }
                    case 7: { // List Mounts
                        std::lock_guard<std::mutex> lock(mountMutex_);
                        std::ostringstream oss;
                        oss << "[";
                        for (size_t i = 0; i < mounts_.size(); ++i) {
                            if (i > 0) oss << ",";
                            oss << "{\"drive\":\"" << JsonEscape(mounts_[i].driveLetter)
                                << "\",\"device\":\"" << JsonEscape(mounts_[i].devPath)
                                << "\",\"label\":\"" << JsonEscape(mounts_[i].volumeLabel)
                                << "\",\"totalBytes\":" << (mounts_[i].engine ? mounts_[i].engine->TotalBytes() : 0) << "}";
                        }
                        oss << "]";
                        respStr = oss.str();
                        break;
                    }
                    default: {
                        status = 404;
                        respStr = "{\"error\":\"Unknown command\"}";
                        break;
                    }
                }
            }
        }

        IpcResponseHeader respHdr{F2FS_IPC_MAGIC, status, static_cast<uint32_t>(respStr.size())};
        WritePipeExact(hPipe, stopEvent_, &respHdr, sizeof(respHdr));
        if (!respStr.empty()) {
            WritePipeExact(hPipe, stopEvent_, respStr.data(), respStr.size());
        }
        FlushFileBuffers(hPipe);
    }
#endif

    void IpcLoop() {
#ifdef _WIN32
        PSECURITY_DESCRIPTOR pSD = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;SY)(A;;GA;;;BA)",
                SDDL_REVISION_1,
                &pSD,
                nullptr)) {
            std::cerr << "[TitanF2FS Daemon] Failed to build pipe DACL: " << GetLastError() << "\n";
            return;
        }
        struct SdGuard {
            PSECURITY_DESCRIPTOR sd;
            ~SdGuard() { if (sd) LocalFree(sd); }
        } sdGuard{pSD};

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = pSD;
        sa.bInheritHandle = FALSE;

        HANDLE connectEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!connectEvt) return;

        while (running_.load()) {
            HANDLE hPipe = CreateNamedPipeW(
                PIPE_NAME,
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES,
                65536, 65536, 1000,
                &sa
            );

            if (hPipe == INVALID_HANDLE_VALUE) {
                if (WaitForSingleObject(stopEvent_, 200) == WAIT_OBJECT_0) break;
                continue;
            }

            ResetEvent(connectEvt);
            OVERLAPPED ov{};
            ov.hEvent = connectEvt;
            BOOL connected = ConnectNamedPipe(hPipe, &ov);
            bool clientReady = false;

            if (connected) {
                clientReady = true;
            } else {
                DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED) {
                    clientReady = true;
                } else if (err == ERROR_IO_PENDING) {
                    HANDLE waitHandles[2] = { stopEvent_, connectEvt };
                    DWORD w = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
                    if (w == WAIT_OBJECT_0 + 1) {
                        DWORD dummy = 0;
                        if (GetOverlappedResult(hPipe, &ov, &dummy, FALSE)) {
                            clientReady = true;
                        }
                    } else {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                    }
                }
            }

            if (clientReady && running_.load()) {
                HandlePipeClient(hPipe);
            }

            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
        }

        CloseHandle(connectEvt);
#endif
    }

    void ScrubLoop() {
        std::unique_lock<std::mutex> cvLock(stopCvMutex_);
        while (running_.load()) {
            if (stopCv_.wait_for(cvLock, std::chrono::hours(24), [this]() { return !running_.load(); })) {
                break;
            }

            std::lock_guard<std::mutex> lock(mountMutex_);
            for (auto& m : mounts_) {
                if (m.engine && m.engine->IsOpen()) {
                    F2fsScrubReport rep{};
                    m.engine->CheckAndScrub(rep);
                }
            }
        }
    }

    std::atomic<bool> running_{false};
    mutable std::mutex mountMutex_;
    std::mutex stopCvMutex_;
    std::condition_variable stopCv_;
    std::vector<MountedEntry> mounts_;
    std::thread ipcThread_;
    std::thread scrubThread_;
#ifdef _WIN32
    HANDLE stopEvent_{nullptr};
#endif
};

} // namespace titanf2fs

namespace {
std::atomic<bool> g_ConsoleStop{false};

void ConsoleSigHandler(int) {
    g_ConsoleStop.store(true, std::memory_order_relaxed);
}

#ifdef _WIN32
BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT ||
        ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT) {
        g_ConsoleStop.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}
#endif

void PrintUsage() {
    std::cout << "TitanF2FS Storage Daemon v1.0.0\n";
    std::cout << "Usage: titanf2fs_svc [--install | --uninstall | --run | --help]\n";
}
} // namespace

#ifdef _WIN32
namespace {
SERVICE_STATUS        g_ServiceStatus{};
SERVICE_STATUS_HANDLE g_StatusHandle{nullptr};

void WINAPI ServiceCtrlHandler(DWORD ctrl) {
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        g_ServiceStatus.dwCurrentState = SERVICE_STOP_PENDING;
        SetServiceStatus(g_StatusHandle, &g_ServiceStatus);
        titanf2fs::TitanF2fsDaemon::Get().Stop();
        g_ServiceStatus.dwCurrentState = SERVICE_STOPPED;
        SetServiceStatus(g_StatusHandle, &g_ServiceStatus);
    }
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
    g_StatusHandle = RegisterServiceCtrlHandlerW(titanf2fs::SERVICE_NAME, ServiceCtrlHandler);
    if (!g_StatusHandle) return;

    g_ServiceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ServiceStatus.dwCurrentState = SERVICE_START_PENDING;
    SetServiceStatus(g_StatusHandle, &g_ServiceStatus);

    titanf2fs::TitanF2fsDaemon::Get().Start();

    g_ServiceStatus.dwCurrentState = SERVICE_RUNNING;
    g_ServiceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    SetServiceStatus(g_StatusHandle, &g_ServiceStatus);

    while (g_ServiceStatus.dwCurrentState == SERVICE_RUNNING) {
        Sleep(500);
    }
}
} // namespace
#endif

int main(int argc, char* argv[]) {
    if (argc > 1) {
        std::string cmd = argv[1];
        if (cmd == "--help" || cmd == "-h" || cmd == "/?" || cmd == "help") {
            PrintUsage();
            return 0;
        }
#ifdef _WIN32
        if (cmd == "--install" || cmd == "install") {
            wchar_t binPath[MAX_PATH];
            GetModuleFileNameW(nullptr, binPath, MAX_PATH);
            SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
            if (!scm) { std::cerr << "[-] Error: Failed to open SCM.\n"; return 1; }
            SC_HANDLE svc = CreateServiceW(
                scm, titanf2fs::SERVICE_NAME, titanf2fs::DISPLAY_NAME, SERVICE_ALL_ACCESS,
                SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                binPath, nullptr, nullptr, nullptr, nullptr, nullptr
            );
            if (svc) {
                std::cout << "[+] TitanF2FS Service registered successfully.\n";
                CloseServiceHandle(svc);
            } else {
                std::cerr << "[-] Error: Failed to register service. Error: " << GetLastError() << "\n";
            }
            CloseServiceHandle(scm);
            return 0;
        } else if (cmd == "--uninstall" || cmd == "uninstall") {
            SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
            if (!scm) return 1;
            SC_HANDLE svc = OpenServiceW(scm, titanf2fs::SERVICE_NAME, DELETE);
            if (svc) {
                DeleteService(svc);
                CloseServiceHandle(svc);
                std::cout << "[+] TitanF2FS Service uninstalled.\n";
            }
            CloseServiceHandle(scm);
            return 0;
        }
#endif
        if (cmd == "--run" || cmd == "run") {
#ifdef _WIN32
            SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
#endif
            std::signal(SIGINT, ConsoleSigHandler);
            std::signal(SIGTERM, ConsoleSigHandler);
            titanf2fs::TitanF2fsDaemon::Get().Start();
            std::cout << "[+] Press Ctrl+C to terminate debug daemon...\n";
            while (!g_ConsoleStop.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            titanf2fs::TitanF2fsDaemon::Get().Stop();
            return 0;
        }
    }

#ifdef _WIN32
    SERVICE_TABLE_ENTRYW serviceTable[] = {
        {const_cast<LPWSTR>(titanf2fs::SERVICE_NAME), ServiceMain},
        {nullptr, nullptr}
    };
    if (!StartServiceCtrlDispatcherW(serviceTable)) {
        PrintUsage();
    }
#else
    std::signal(SIGINT, ConsoleSigHandler);
    std::signal(SIGTERM, ConsoleSigHandler);
    std::cout << "Starting TitanF2FS daemon in console mode...\n";
    titanf2fs::TitanF2fsDaemon::Get().Start();
    while (!g_ConsoleStop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    titanf2fs::TitanF2fsDaemon::Get().Stop();
#endif
    return 0;
}
