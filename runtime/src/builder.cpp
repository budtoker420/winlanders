// SPDX-License-Identifier: GPL-2.0-or-later
// Game DLL builder (builder.h). Runs once per game, on the first start with that disc (and again after an
// update that changes the recompiler or its inputs):
//   1. ppcrecomp, in-process: main.dol + data\<key>\*.txt -> cache\<key>\src\*.cpp
//   2. clang-cl, several jobs in parallel: -> cache\<key>\obj\*.obj
//   3. lld-link: -> game\<key>.dll
// The C++ is compiled freestanding (WL_FREESTANDING: no CRT or Windows SDK headers, /NODEFAULTLIB), so the
// clang-cl + lld-link in the release's toolchain\ folder are all it needs.
#include "builder.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>
#include <vector>

#include <driver.h>  // recomp/src: ppcrecomp as a library

#include "game_dll.h"
#include "rt.h"

namespace rt::builder {
namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------- tools

bool has_tools(const fs::path& dir) {
    std::error_code ec;
    return !dir.empty() && fs::exists(dir / "clang-cl.exe", ec) && fs::exists(dir / "lld-link.exe", ec);
}

std::string run_capture(const std::wstring& cmd) {  // a short helper process's stdout (vswhere)
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return "";
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring c = cmd;
    std::string out;
    if (CreateProcessW(nullptr, c.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(wr);
        wr = nullptr;
        char buf[512];
        DWORD n;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) out.append(buf, n);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (wr) CloseHandle(wr);
    CloseHandle(rd);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

// clang-cl + lld-link: WL_TOOLCHAIN, the release's toolchain\ folder, an installed LLVM, or the LLVM
// component of Visual Studio (developers).
fs::path find_toolchain() {
    if (const char* e = std::getenv("WL_TOOLCHAIN"); e && has_tools(e)) return e;
    fs::path exe = game_dll::exe_dir();
    if (has_tools(exe / "toolchain")) return exe / "toolchain";
    for (const char* var : {"ProgramFiles", "ProgramW6432"})
        if (const char* pf = std::getenv(var); pf && has_tools(fs::path(pf) / "LLVM" / "bin")) return fs::path(pf) / "LLVM" / "bin";
    if (const char* pf86 = std::getenv("ProgramFiles(x86)")) {
        fs::path vswhere = fs::path(pf86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe";
        std::error_code ec;
        if (fs::exists(vswhere, ec)) {
            std::string vs = run_capture(L"\"" + vswhere.wstring() + L"\" -latest -products * -property installationPath");
            if (!vs.empty() && has_tools(fs::path(vs) / "VC" / "Tools" / "Llvm" / "x64" / "bin"))
                return fs::path(vs) / "VC" / "Tools" / "Llvm" / "x64" / "bin";
        }
    }
    return {};
}

// The headers and CRT stub the game code compiles against: sdk\ in a release, runtime\ in the source tree.
bool find_sdk(fs::path& include, fs::path& crt_stub) {
    std::error_code ec;
    fs::path exe = game_dll::exe_dir();
    std::vector<std::pair<fs::path, fs::path>> candidates = {
        {exe / "sdk" / "include", exe / "sdk" / "crt_stub.cpp"},
        {exe.parent_path() / "runtime" / "include", exe.parent_path() / "runtime" / "game_sdk" / "crt_stub.cpp"},
        {fs::current_path(ec) / "runtime" / "include", fs::current_path(ec) / "runtime" / "game_sdk" / "crt_stub.cpp"},
    };
    for (auto& [inc, stub] : candidates)
        if (fs::exists(inc / "ppc" / "context.h", ec) && fs::exists(stub, ec)) {
            include = inc;
            crt_stub = stub;
            return true;
        }
    return false;
}

std::wstring q(const fs::path& p) { return L"\"" + p.wstring() + L"\""; }

// ---------------------------------------------------------------- progress window

struct Progress {
    std::atomic<int> phase{0};  // 0 recompile, 1 compile, 2 link, 3 done
    std::atomic<int> done{0}, total{1};
    std::atomic<bool> cancel{false}, finished{false};
    std::string game;
};

constexpr int kIdText = 101, kIdBar = 102, kIdCancel = 103;
constexpr UINT_PTR kTimer = 1;

LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* pr = (Progress*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_CREATE: {
        auto* cs = (CREATESTRUCTW*)lp;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HWND t = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 16, 14, 448, 40, h, (HMENU)(INT_PTR)kIdText,
                                 nullptr, nullptr);
        HWND b = CreateWindowExW(0, PROGRESS_CLASSW, nullptr, WS_CHILD | WS_VISIBLE | PBS_SMOOTH, 16, 60, 448, 18, h,
                                 (HMENU)(INT_PTR)kIdBar, nullptr, nullptr);
        HWND c = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 384, 90, 80, 26, h,
                                 (HMENU)(INT_PTR)kIdCancel, nullptr, nullptr);
        for (HWND w : {t, c}) SendMessageW(w, WM_SETFONT, (WPARAM)font, TRUE);
        SendMessageW(b, PBM_SETRANGE32, 0, 1000);
        SetTimer(h, kTimer, 200, nullptr);
        return 0;
    }
    case WM_TIMER: {
        if (!pr) return 0;
        static const wchar_t* kPhase[] = {L"Recompiling the game's code from your disc", L"Compiling", L"Linking",
                                          L"Done"};
        int ph = std::clamp(pr->phase.load(), 0, 3), d = pr->done, t = std::max(1, pr->total.load());
        wchar_t text[256];
        std::wstring game = fs::path(pr->game).wstring();
        if (ph == 1)
            swprintf(text, 256, L"Preparing %ls (first start only, takes a few minutes).\n%ls: %d of %d files", game.c_str(),
                     kPhase[ph], d, t);
        else
            swprintf(text, 256, L"Preparing %ls (first start only, takes a few minutes).\n%ls...", game.c_str(), kPhase[ph]);
        SetDlgItemTextW(h, kIdText, text);
        // Recompiling ~10%, compiling ~85%, linking the rest.
        int pos = ph == 0 ? 30 : ph == 1 ? 100 + 850 * d / t : ph == 2 ? 960 : 1000;
        SendDlgItemMessageW(h, kIdBar, PBM_SETPOS, pos, 0);
        if (pr->finished) DestroyWindow(h);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == kIdCancel && pr) {
            pr->cancel = true;
            EnableWindow(GetDlgItem(h, kIdCancel), FALSE);
        }
        return 0;
    case WM_CLOSE:
        if (pr) pr->cancel = true;
        return 0;  // closes when the worker has stopped
    case WM_DESTROY:
        KillTimer(h, kTimer);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Runs `work` on a thread while the progress window is shown; returns when both are done.
void with_progress(Progress& pr, const std::function<void()>& work) {
    std::thread worker([&] {
        work();
        pr.phase = 3;
        pr.finished = true;
    });
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    WNDCLASSW wc{};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512))  /* IDC_ARROW */;
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"WinlandersBuilder";
    RegisterClassW(&wc);
    RECT r{0, 0, 480, 130};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRect(&r, style, FALSE);
    int w = r.right - r.left, hgt = r.bottom - r.top;
    HWND h = CreateWindowExW(0, wc.lpszClassName, L"Winlanders", style, (GetSystemMetrics(SM_CXSCREEN) - w) / 2,
                             (GetSystemMetrics(SM_CYSCREEN) - hgt) / 2, w, hgt, nullptr, nullptr, wc.hInstance, &pr);
    if (h) {
        ShowWindow(h, SW_SHOW);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    worker.join();
}

// ---------------------------------------------------------------- jobs

struct Job {
    std::wstring cmd;
    fs::path log;
    std::string name;
};

// Runs the jobs, up to `parallel` at a time. Returns the names of the failed ones (all remaining on cancel).
std::vector<std::string> run_jobs(const std::vector<Job>& jobs, int parallel, Progress& pr) {
    struct Running {
        HANDLE process;
        size_t job;
    };
    std::vector<Running> running;
    std::vector<std::string> failed;
    size_t next = 0;
    while ((next < jobs.size() || !running.empty())) {
        if (pr.cancel) {
            for (auto& r : running) {
                TerminateProcess(r.process, 1);
                WaitForSingleObject(r.process, 5000);
                CloseHandle(r.process);
            }
            failed.push_back("(cancelled)");
            return failed;
        }
        while (next < jobs.size() && (int)running.size() < parallel && failed.empty()) {
            const Job& j = jobs[next];
            SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
            HANDLE out = CreateFileW(j.log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, nullptr);
            STARTUPINFOW si{sizeof si};
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdOutput = si.hStdError = out;
            si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
            PROCESS_INFORMATION pi{};
            std::wstring cmd = j.cmd;
            BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
            if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
            if (!ok) {
                failed.push_back(j.name + " (could not start the compiler, error " + std::to_string(GetLastError()) + ")");
                next++;
                break;
            }
            CloseHandle(pi.hThread);
            running.push_back({pi.hProcess, next++});
        }
        if (running.empty()) break;
        std::vector<HANDLE> hs;
        for (auto& r : running) hs.push_back(r.process);
        DWORD w = WaitForMultipleObjects((DWORD)hs.size(), hs.data(), FALSE, 100);
        if (w >= WAIT_OBJECT_0 && w < WAIT_OBJECT_0 + hs.size()) {
            Running r = running[w - WAIT_OBJECT_0];
            running.erase(running.begin() + (w - WAIT_OBJECT_0));
            DWORD code = 1;
            GetExitCodeProcess(r.process, &code);
            CloseHandle(r.process);
            if (code != 0) failed.push_back(jobs[r.job].name);
            pr.done++;
        }
        if (!failed.empty() && running.empty()) break;  // stop at the first failure, once running jobs end
    }
    return failed;
}

std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), {});
}

}  // namespace

uint64_t inputs_hash(const std::string& symbols, const std::string& names, const std::string& hooks,
                     const std::string& overrides) {
    return ppcrecomp_inputs_hash(symbols, names, hooks, overrides);
}

bool build(const game::Profile& p, const std::string& dol, const std::string& inputs, const std::string& out_dll,
           std::string& error) {
    using clock = std::chrono::steady_clock;
    std::error_code ec;
    if (inputs.empty()) {
        error = std::string("The recompiler data for ") + p.name + " is missing (data\\" + p.key +
                "\\symbols.txt). Extract the Winlanders release again.";
        return false;
    }
    fs::path tools = find_toolchain(), include, crt_stub;
    if (tools.empty()) {
        error = "Winlanders builds the game's code once on this PC, from your disc, and needs its compiler for that: the "
                "toolchain folder from the release is missing.\n\nExtract the Winlanders release again, or install LLVM "
                "(for example: winget install LLVM.LLVM).";
        return false;
    }
    if (!find_sdk(include, crt_stub)) {
        error = "Winlanders builds the game's code once on this PC, and the sdk folder from the release is missing. "
                "Extract the Winlanders release again.";
        return false;
    }
    fs::path work = fs::absolute(fs::path("cache") / p.key, ec), src = work / "src", obj = work / "obj";
    fs::remove_all(src, ec);
    fs::remove_all(obj, ec);
    fs::create_directories(src, ec);
    fs::create_directories(obj, ec);
    fs::create_directories(fs::path(out_dll).parent_path(), ec);
    fs::path build_log = work / "build.log";
    fs::remove(build_log, ec);
    log("build", "toolchain %s, sdk %s, inputs %s", tools.string().c_str(), include.string().c_str(), inputs.c_str());

    MEMORYSTATUSEX ms{sizeof ms};
    GlobalMemoryStatusEx(&ms);
    int cores = (int)std::max(1u, std::thread::hardware_concurrency());
    int by_ram = (int)(ms.ullAvailPhys / (1536ull << 20));
    int parallel = std::clamp(std::min(cores - 1, by_ram), 1, 32);
    log("build", "%d parallel jobs (%d threads, %llu MB free)", parallel, cores,
        (unsigned long long)(ms.ullAvailPhys >> 20));

    Progress pr;
    pr.game = p.name;
    std::string failure;
    auto t0 = clock::now();
    with_progress(pr, [&] {
        // 1. Recompile.
        fs::path in(inputs);
        std::vector<std::string> args = {"ppcrecomp", "--module", p.key, "--dol", dol, "--symbols", (in / "symbols.txt").string(),
                                         "--out", src.string()};
        for (const char* f : {"names", "hooks", "overrides"})
            if (fs::exists(in / (std::string(f) + ".txt"), ec)) {
                args.push_back(std::string("--") + f);
                args.push_back((in / (std::string(f) + ".txt")).string());
            }
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        if (ppcrecomp_main((int)argv.size(), argv.data()) != 0) {
            failure = "Recompiling the game's code failed (see winlanders.log).";
            return;
        }
        auto t1 = clock::now();
        log("build", "recompiled in %.1f s", std::chrono::duration<double>(t1 - t0).count());
        if (pr.cancel) { failure = "cancelled"; return; }

        // 2. Compile. Same code generation as the developer build (CMakeLists.txt, game DLL targets).
        std::vector<Job> jobs;
        const std::wstring cl = q(tools / "clang-cl.exe");
        const std::wstring common = L" /nologo /c /X /O2 /Ob2 /DNDEBUG /GS- /GR- /Zl -mfma -mavx2 -mlzcnt -clang:-fno-math-errno -fno-strict-aliasing"
                                    L" -Wno-unused-label -Wno-unused-variable -DWL_GAME_DLL -DWL_FREESTANDING";
        std::vector<fs::path> sources;
        for (auto& e : fs::directory_iterator(src, ec))
            if (e.path().extension() == ".cpp") sources.push_back(e.path());
        // Biggest first: the long jobs start early, so the last minutes are not one file on one core.
        std::sort(sources.begin(), sources.end(), [](auto& a, auto& b) { return fs::file_size(a) > fs::file_size(b); });
        for (auto& s : sources) {
            fs::path o = obj / s.filename().replace_extension(".obj");
            jobs.push_back({cl + common + L" -std:c++20 -I" + q(include) + L" -I" + q(src) + L" /Fo" + q(o) + L" " + q(s),
                            fs::path(o).replace_extension(".log"), s.filename().string()});
        }
        jobs.push_back({cl + L" /nologo /c /X /O2 /GS- /GR- /Zl -std:c++20 /Fo" + q(obj / "crt_stub.obj") + L" " + q(crt_stub),
                        obj / "crt_stub.log", "crt_stub.cpp"});
        pr.total = (int)jobs.size();
        pr.done = 0;
        pr.phase = 1;
        std::vector<std::string> failed = run_jobs(jobs, parallel, pr);
        if (!failed.empty()) {
            std::ofstream bl(build_log, std::ios::binary);
            for (auto& j : jobs)
                if (std::find(failed.begin(), failed.end(), j.name) != failed.end())
                    bl << "==== " << j.name << "\n" << read_text(j.log) << "\n";
            failure = failed[0] == "(cancelled)" ? "cancelled" : "Compiling the game's code failed (" + failed[0] + ").";
            return;
        }
        auto t2 = clock::now();
        log("build", "compiled %zu files in %.1f s", jobs.size(), std::chrono::duration<double>(t2 - t1).count());

        // 3. Link.
        pr.phase = 2;
        fs::path tmp = fs::absolute(out_dll + ".tmp", ec), rsp = obj / "link.rsp";
        {
            std::wofstream r(rsp);
            r << L"/nologo /DLL /NOENTRY /NODEFAULTLIB /MACHINE:X64 /OPT:REF /OPT:NOICF\n";
            r << L"/IMPLIB:" << q(obj / "game.lib") << L"\n/OUT:" << q(tmp) << L"\n";
            for (auto& e : fs::directory_iterator(obj, ec))
                if (e.path().extension() == ".obj") r << q(e.path()) << L"\n";
        }
        std::vector<Job> link = {{q(tools / "lld-link.exe") + L" @" + q(rsp), obj / "link.log", "link"}};
        pr.total = 1;
        pr.done = 0;
        failed = run_jobs(link, 1, pr);
        if (!failed.empty()) {
            std::ofstream(build_log, std::ios::binary) << "==== link\n" << read_text(obj / "link.log");
            failure = failed[0] == "(cancelled)" ? "cancelled" : "Linking the game's code failed.";
            return;
        }
        if (!MoveFileExW(tmp.c_str(), fs::absolute(out_dll, ec).c_str(), MOVEFILE_REPLACE_EXISTING)) {
            failure = "Could not write " + out_dll + " (error " + std::to_string(GetLastError()) + ").";
            return;
        }
        log("build", "linked %s in %.1f s", out_dll.c_str(), std::chrono::duration<double>(clock::now() - t2).count());
    });
    fs::remove(fs::path(out_dll + ".tmp"), ec);
    fs::remove_all(src, ec);
    fs::remove_all(obj, ec);
    if (!failure.empty()) {
        log("build", "failed: %s", failure.c_str());
        error = failure == "cancelled" ? "Preparing the game was cancelled. It starts again on the next start of Winlanders."
                                       : failure + (fs::exists(build_log, ec) ? "\n\nDetails: " + build_log.string() : "");
        return false;
    }
    fs::remove(work, ec);              // empty after a successful build
    fs::remove(work.parent_path(), ec);  // cache\ too, unless another game left a build.log there
    log("build", "%s ready in %.1f s", out_dll.c_str(), std::chrono::duration<double>(clock::now() - t0).count());
    return true;
}

}  // namespace rt::builder
