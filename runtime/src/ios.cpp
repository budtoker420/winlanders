// SPDX-License-Identifier: GPL-2.0-or-later
// IOS (Starlet) services, implemented natively and reached through the IPC mailbox.
//
// Request block (physical address in PPCMSG), 0x40 bytes:
//   +0 cmd  +4 result  +8 fd  +0xC args[5]
// Reply: result written, cmd := 8 (reply), +8 := original cmd, then ARMMSG := request.
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "disc.h"
#include "game.h"
#include "portal.h"
#include "rt.h"

namespace fs = std::filesystem;

namespace rt {
namespace {

enum Cmd : uint32_t { OPEN = 1, CLOSE = 2, READ = 3, WRITE = 4, SEEK = 5, IOCTL = 6, IOCTLV = 7 };
constexpr int32_t IPC_ENOENT = -6, IPC_EINVAL = -4;

struct Request {
    uint32_t addr;  // virtual
    uint32_t cmd;
    int32_t fd;
    uint32_t arg(int i) const { return r32(addr + 0xC + i * 4); }
};
struct Vec {
    uint32_t addr, size;
};

struct Device {
    std::string name;
    virtual ~Device() = default;
    virtual int32_t open(uint32_t mode) { (void)mode; return 0; }
    virtual int32_t close() { return 0; }
    virtual int32_t read(uint32_t buf, uint32_t len) { (void)buf; (void)len; return IPC_EINVAL; }
    virtual int32_t write(uint32_t buf, uint32_t len) { (void)buf; (void)len; return IPC_EINVAL; }
    virtual int32_t seek(int32_t off, uint32_t whence) { (void)off; (void)whence; return IPC_EINVAL; }
    // Return false to keep the request pending (IOS replies later or never).
    virtual bool ioctl(uint32_t no, Vec in, Vec out, int32_t& result) {
        log("ios", "%s: unhandled ioctl %X (in %08X/%X out %08X/%X)", name.c_str(), no, in.addr, in.size, out.addr,
            out.size);
        result = 0;
        return true;
    }
    virtual bool ioctlv(uint32_t no, const std::vector<Vec>& in, const std::vector<Vec>& io, int32_t& result) {
        log("ios", "%s: unhandled ioctlv %X (%zu in, %zu io)", name.c_str(), no, in.size(), io.size());
        for (auto& v : in) log("ios", "    in  %08X/%X", v.addr, v.size);
        for (auto& v : io) log("ios", "    io  %08X/%X", v.addr, v.size);
        result = 0;
        return true;
    }
};

// /dev/stm/*: state transition manager (power/reset). The event hook is held forever.
struct Stm : Device {
    bool ioctl(uint32_t no, Vec in, Vec out, int32_t& result) override {
        (void)in; (void)out;
        if (name == "/dev/stm/eventhook" && no == 0x1000) return false;  // reply only on power/reset events
        result = 0;
        return true;
    }
};

// /dev/es: e-ticket services. Only what the disc boot path asks for.
struct Es : Device {
    const uint64_t kTitleId = game::profile().title_id;  // devices open after the game is selected
    bool ioctlv(uint32_t no, const std::vector<Vec>& in, const std::vector<Vec>& io, int32_t& result) override {
        result = 0;
        switch (no) {
        case 0x20:  // GetTitleID
            if (!io.empty()) { w32(io[0].addr, (uint32_t)(kTitleId >> 32)); w32(io[0].addr + 4, (uint32_t)kTitleId); }
            return true;
        case 0x1D: {  // GetDataDir(titleid) -> path
            if (io.empty()) break;
            uint64_t t = in.empty() ? kTitleId : ((uint64_t)r32(in[0].addr) << 32 | r32(in[0].addr + 4));
            char path[64];
            std::snprintf(path, sizeof path, "/title/%08x/%08x/data", (uint32_t)(t >> 32), (uint32_t)t);
            std::memcpy(ptr(io[0].addr), path, std::min<size_t>(std::strlen(path) + 1, io[0].size));
            return true;
        }
        default: break;
        }
        return Device::ioctlv(no, in, io, result);
    }
};

// /dev/di: disc interface. Success is DI result 1 (not 0).
struct Di : Device {
    static constexpr int32_t kOk = 1;
    bool ioctl(uint32_t no, Vec in, Vec out, int32_t& result) override {
        result = kOk;
        if (out.addr && out.size) std::memset(ptr(out.addr), 0, out.size);
        switch (no) {
        case 0x12:  // Inquiry: drive revision/date
            if (out.size >= 8) { w32(out.addr, 0x00000002); w32(out.addr + 4, 0x20080714); }
            return true;
        case 0x70:  // ReadDiskID
            disc::read(0, std::min<uint32_t>(out.size, 0x20), ptr(out.addr));
            return true;
        case 0x71: {  // Read(length, offset>>2) from the open partition
            uint32_t len = r32(in.addr + 4);
            uint64_t off = (uint64_t)r32(in.addr + 8) << 2;
            if (len > out.size) len = out.size;
            if (!disc::read(off, len, ptr(out.addr))) result = 2;  // drive error
            return true;
        }
        case 0x88: if (out.size >= 4) w32(out.addr, 2); return true;  // GetCoverStatus: disc present
        case 0x7A: case 0x86: case 0x95: case 0x96: case 0xE0: case 0xE3: case 0xE4: case 0x8E: case 0xD9:
            return true;  // cover/status/error registers all clear; motor/config commands accepted
        default: break;
        }
        log("ios", "/dev/di: ioctl %X (in %08X/%X out %08X/%X) -> ok", no, in.addr, in.size, out.addr, out.size);
        return true;
    }
    bool ioctlv(uint32_t no, const std::vector<Vec>& in, const std::vector<Vec>& io, int32_t& result) override {
        result = kOk;
        if (no == 0x8B) {  // OpenPartition: already open (booted from it)
            for (auto& v : io) if (v.addr) std::memset(ptr(v.addr), 0, v.size);
            return true;
        }
        Device::ioctlv(no, in, io, result);
        result = kOk;
        return true;
    }
};

// ---- NAND (ISFS) backed by a host directory ----
constexpr int32_t FS_EINVAL = -101, FS_EEXIST = -105, FS_ENOENT = -106;
fs::path g_nand_root = "nand";
fs::path nand_path(const std::string& p) { return g_nand_root / fs::path(p.substr(p[0] == '/' ? 1 : 0)); }

struct NandFile : Device {
    std::fstream f;
    uint32_t pos = 0;
    int32_t read(uint32_t buf, uint32_t len) override {
        f.clear();
        f.seekg(pos);
        f.read((char*)ptr(buf), len);
        uint32_t n = (uint32_t)f.gcount();
        pos += n;
        return (int32_t)n;
    }
    int32_t write(uint32_t buf, uint32_t len) override {
        f.clear();
        f.seekp(pos);
        f.write((const char*)ptr(buf), len);
        f.flush();
        pos += len;
        return (int32_t)len;
    }
    int32_t seek(int32_t off, uint32_t whence) override {
        f.clear();
        f.seekg(0, std::ios::end);
        int64_t size = (int64_t)f.tellg(), base = whence == 0 ? 0 : whence == 1 ? pos : size;
        int64_t np = base + off;
        if (np < 0 || np > size) return FS_EINVAL;
        pos = (uint32_t)np;
        return (int32_t)pos;
    }
    bool ioctl(uint32_t no, Vec in, Vec out, int32_t& result) override {
        (void)in;
        if (no == 0xB && out.size >= 8) {  // GetFileStats: size, position
            f.clear();
            f.seekg(0, std::ios::end);
            w32(out.addr, (uint32_t)f.tellg());
            w32(out.addr + 4, pos);
            result = 0;
            return true;
        }
        return Device::ioctl(no, in, out, result);
    }
};

std::string guest_string(uint32_t va, size_t max = 256);

struct Fs : Device {
    bool ioctl(uint32_t no, Vec in, Vec out, int32_t& result) override {
        bool r = ioctl_impl(no, in, out, result);
        log("fs", "ioctl %u path \"%s\" -> %d", no, in.size >= 6 ? guest_string(in.addr + (no == 3 || no == 9 ? 6 : 0), 64).c_str() : "", result);
        return r;
    }
    bool ioctl_impl(uint32_t no, Vec in, Vec out, int32_t& result) {
        result = 0;
        switch (no) {
        case 3: case 9: {  // CreateDir / CreateFile: {u32 owner, u16 group, char path[64], perms...}
            fs::path p = nand_path(guest_string(in.addr + 6, 64));
            std::error_code ec;
            if (fs::exists(p, ec)) { result = FS_EEXIST; return true; }
            if (no == 3) fs::create_directories(p, ec);
            else { fs::create_directories(p.parent_path(), ec); std::ofstream(p, std::ios::binary); }
            return true;
        }
        case 6: {  // GetAttr(path) -> attr block
            fs::path p = nand_path(guest_string(in.addr, 64));
            if (!fs::exists(p)) { result = FS_ENOENT; return true; }
            if (out.size >= 0x4C) {
                std::memset(ptr(out.addr), 0, out.size);
                w32(out.addr, 0x1000);  // owner
                std::memcpy(ptr(out.addr + 6), ptr(in.addr), 64);
                w8(out.addr + 0x46, 3); w8(out.addr + 0x47, 3); w8(out.addr + 0x48, 3);
            }
            return true;
        }
        case 7: {  // Delete(path)
            std::error_code ec;
            if (!fs::remove_all(nand_path(guest_string(in.addr, 64)), ec)) result = FS_ENOENT;
            return true;
        }
        case 8: {  // Rename(from[64], to[64])
            std::error_code ec;
            fs::path to = nand_path(guest_string(in.addr + 64, 64));
            fs::create_directories(to.parent_path(), ec);
            fs::rename(nand_path(guest_string(in.addr, 64)), to, ec);
            if (ec) result = FS_ENOENT;
            return true;
        }
        case 5: return true;  // SetAttr
        case 2:  // GetStats: plenty of free space
            if (out.size >= 0x1C) {
                std::memset(ptr(out.addr), 0, out.size);
                w32(out.addr, 0x4000);         // cluster size
                w32(out.addr + 4, 0x3000);     // free clusters
                w32(out.addr + 0x14, 0x1000);  // free inodes
            }
            return true;
        default: return Device::ioctl(no, in, out, result);
        }
    }
    bool ioctlv(uint32_t no, const std::vector<Vec>& in, const std::vector<Vec>& io, int32_t& result) override {
        bool r = ioctlv_impl(no, in, io, result);
        log("fs", "ioctlv %u path \"%s\" -> %d%s", no, in.empty() ? "" : guest_string(in[0].addr, 64).c_str(), result,
            no == 0xC && io.size() >= 2 ? (" (clusters " + std::to_string(r32(io[0].addr)) + ", inodes " + std::to_string(r32(io[1].addr)) + ")").c_str() : "");
        return r;
    }
    bool ioctlv_impl(uint32_t no, const std::vector<Vec>& in, const std::vector<Vec>& io, int32_t& result) {
        result = 0;
        if (no == 4 && !in.empty()) {  // ReadDir(path[, max]) -> count[, names]
            fs::path p = nand_path(guest_string(in[0].addr, 64));
            if (!fs::is_directory(p)) { result = FS_ENOENT; return true; }
            std::vector<std::string> names;
            for (auto& e : fs::directory_iterator(p)) names.push_back(e.path().filename().string());
            if (in.size() == 1 && !io.empty()) { w32(io[0].addr, (uint32_t)names.size()); return true; }
            if (io.size() >= 2) {
                uint32_t max = r32(in[1].addr), at = io[0].addr, n = 0;
                for (auto& s : names) {
                    if (n == max || at + s.size() + 1 > io[0].addr + io[0].size) break;
                    std::memcpy(ptr(at), s.c_str(), s.size() + 1);
                    at += (uint32_t)s.size() + 1;
                    n++;
                }
                w32(io[1].addr, n);
            }
            return true;
        }
        if (no == 0xC && io.size() >= 2 && !in.empty()) {  // GetUsage(path) -> clusters, inodes
            // Like IOS: the directory itself is one inode; every file/dir below adds one;
            // file data is counted in 16 KB clusters.
            fs::path p = nand_path(guest_string(in[0].addr, 64));
            std::error_code ec;
            if (!fs::is_directory(p, ec)) { result = FS_ENOENT; return true; }
            uint32_t clusters = 0, inodes = 1;
            for (auto& e : fs::recursive_directory_iterator(p, ec)) {
                inodes++;
                if (e.is_regular_file(ec)) clusters += (uint32_t)((e.file_size(ec) + 0x3FFF) / 0x4000);
            }
            w32(io[0].addr, clusters);
            w32(io[1].addr, inodes);
            return true;
        }
        return Device::ioctlv(no, in, io, result);
    }
};

// Anything we have not implemented yet: opens succeed so we can see what the guest asks next.
struct Stub : Device {};

// ---- Requests completed later (timed replies, held hooks) ----
uint32_t g_current_pa = 0;  // physical address of the request being executed
struct Deferred {
    uint64_t at;
    uint32_t pa;
    int32_t result;
};
std::vector<Deferred> g_deferred;

void complete(uint32_t pa, int32_t result) {
    uint32_t va = p2v(pa);
    uint32_t cmd = r32(va);
    w32(va + 4, (uint32_t)result);
    w32(va + 8, cmd);
    w32(va + 0, 8);
    ios_reply(pa);
}
void defer(int32_t result, uint32_t delay_us) {
    g_deferred.push_back({timebase() + (uint64_t)delay_us * kTbHz / 1000000, g_current_pa, result});
}

// /dev/usb/hid (IOS HID v4) with one device attached: the virtual Portal of Power.
struct Hid : Device {
    static constexpr int32_t kVersion = 0x40001;
    static constexpr uint32_t kPortalId = 0;
    uint32_t hook_pa = 0, hook_out = 0;
    bool changes = true, shut_down = false;

    // Device-change list: {u32 size, u32 id, descriptors padded to 4 bytes}..., 0xFFFFFFFF.
    static void write_device_list(uint32_t out) {
        uint8_t d[60] = {};
        const uint8_t dev[18] = {0x12, 1, 0x00, 0x02, 0, 0, 0, 0x40, 0x14, 0x30, 0x01, 0x50, 0x01, 0x00, 1, 2, 0, 1};
        const uint8_t cfg[9] = {9, 2, 0x00, 0x29, 1, 1, 0, 0x80, 0xFA};
        const uint8_t itf[9] = {9, 4, 0, 0, 2, 3, 0, 0, 0};
        const uint8_t ep_in[7] = {7, 5, 0x81, 3, 0x00, 0x40, 1};
        const uint8_t ep_out[7] = {7, 5, 0x02, 3, 0x00, 0x40, 1};
        std::memcpy(d + 0, dev, 18);      // 20
        std::memcpy(d + 20, cfg, 9);      // 12
        std::memcpy(d + 32, itf, 9);      // 12
        std::memcpy(d + 44, ep_in, 7);    // 8
        std::memcpy(d + 52, ep_out, 7);   // 8
        w32(out, 8 + sizeof d);
        w32(out + 4, kPortalId);
        std::memcpy(ptr(out + 8), d, sizeof d);
        w32(out + 8 + sizeof d, 0xFFFFFFFF);
    }

    bool ioctl(uint32_t no, Vec in, Vec out, int32_t& result) override {
        result = 0;
        switch (no) {
        case 6: result = kVersion; return true;  // GetVersion
        case 0:                                    // GetDeviceChange: answered now if something changed, else held
            if (shut_down) { w32(out.addr, 0xFFFFFFFF); result = -1; return true; }
            if (changes) {
                changes = false;
                write_device_list(out.addr);
                log("portal", "USB: Portal of Power attached");
                return true;
            }
            hook_pa = g_current_pa;
            hook_out = out.addr;
            return false;
        case 7:  // Shutdown: release the held device-change hook
            if (hook_pa) {
                w32(hook_out, 0xFFFFFFFF);
                complete(hook_pa, -1);
                hook_pa = 0;
                shut_down = true;
            }
            return true;
        case 1: case 8: return true;  // suspend / cancel interrupt
        case 2: {                     // control transfer
            if (in.size < 32) { result = IPC_EINVAL; return true; }
            if (r32(in.addr + 16) != kPortalId) { result = IPC_ENOENT; return true; }
            uint8_t type = r8(in.addr + 20), req = r8(in.addr + 21);
            uint16_t len = r16(in.addr + 26);
            uint32_t data = r32(in.addr + 28) ? p2v(r32(in.addr + 28)) : 0;
            if (type == 0x21 && req == 0x09 && data) {  // SET_REPORT: portal command
                result = portal::command(ptr(data), len) ? 8 + len : IPC_EINVAL;
            } else if (type == 0x21 && (req == 0x0A || req == 0x0B)) {
                result = 8;
            } else {
                result = IPC_EINVAL;
            }
            return true;
        }
        case 3: {  // interrupt IN: status / queued reply, after the portal's latency
            if (in.size < 32) { result = IPC_EINVAL; return true; }
            uint32_t len = r32(in.addr + 24);
            uint32_t data = r32(in.addr + 28) ? p2v(r32(in.addr + 28)) : 0;
            uint8_t buf[32];
            uint32_t delay = portal::poll(buf);
            uint32_t n = std::min<uint32_t>(len, 32);
            if (data) std::memcpy(ptr(data), buf, n);
            defer((int32_t)n, delay);
            return false;
        }
        case 4:  // interrupt OUT (portal speaker audio): accepted
            result = (int32_t)r32(in.addr + 24);
            return true;
        default: return Device::ioctl(no, in, out, result);
        }
    }
};

// /dev/net/*: a console with no network connection. Opens work; every request fails.
struct Net : Device {
    int logged = 0;
    bool ioctl(uint32_t no, Vec in, Vec out, int32_t& result) override {
        if (logged++ < 4) log("ios", "%s: ioctl %X -> no network", name.c_str(), no);
        (void)in;
        // NWC24iStartupSocket: per game (game.h net_offline_reply). Offline-console answer = request
        // handled, NWC24 error -2 (failed), socket error in the second word. An IOS-level error makes
        // the SO library's SOStartup take its fatal path: the startup stays "in progress", so later
        // SOStartup calls return busy at once (what Spyro's Adventure relies on) and SOCleanup stays
        // busy (which hangs Giants at boot).
        if (name == "/dev/net/kd/request" && no == 8 && out.size >= 8 && game::profile().net_offline_reply) {
            w32(out.addr, (uint32_t)-2);
            w32(out.addr + 4, (uint32_t)-26);
            result = 0;
            return true;
        }
        result = -1;
        return true;
    }
    bool ioctlv(uint32_t no, const std::vector<Vec>& in, const std::vector<Vec>& io, int32_t& result) override {
        if (logged++ < 4) log("ios", "%s: ioctlv %X -> no network", name.c_str(), no);
        (void)in; (void)io;
        result = -1;
        return true;
    }
};

// /dev/usb/oh1/57e/305: the Bluetooth module (Wii Remotes). Controllers are injected at
// the KPAD level instead, so the radio is present but silent: requests are never answered.
struct Bluetooth : Device {
    int logged = 0;
    bool ioctl(uint32_t no, Vec, Vec, int32_t&) override {
        if (logged++ < 2) log("ios", "bluetooth: ioctl %X held (no radio traffic)", no);
        return false;
    }
    bool ioctlv(uint32_t no, const std::vector<Vec>&, const std::vector<Vec>&, int32_t&) override {
        if (logged++ < 2) log("ios", "bluetooth: ioctlv %X held (no radio traffic)", no);
        return false;
    }
};

std::map<int32_t, std::unique_ptr<Device>> g_fds;
int32_t g_next_fd = 0;

int32_t g_open_error = 0;

std::unique_ptr<Device> make_device(const std::string& path, uint32_t mode) {
    std::unique_ptr<Device> d;
    g_open_error = IPC_ENOENT;
    if (path.rfind("/dev/stm/", 0) == 0) d = std::make_unique<Stm>();
    else if (path == "/dev/es") d = std::make_unique<Es>();
    else if (path == "/dev/di") d = std::make_unique<Di>();
    else if (path == "/dev/fs") d = std::make_unique<Fs>();
    else if (path.rfind("/dev/net", 0) == 0) d = std::make_unique<Net>();
    else if (path == "/dev/usb/oh1/57e/305") d = std::make_unique<Bluetooth>();
    else if (path == "/dev/usb/hid") d = std::make_unique<Hid>();
    else if (path.rfind("/dev/", 0) == 0) d = std::make_unique<Stub>();
    else {  // NAND file
        fs::path p = nand_path(path);
        if (!fs::is_regular_file(p)) { g_open_error = FS_ENOENT; return nullptr; }
        auto f = std::make_unique<NandFile>();
        f->f.open(p, std::ios::binary | std::ios::in | ((mode & 2) ? std::ios::out : std::ios::openmode{}));
        if (!f->f) { g_open_error = FS_ENOENT; return nullptr; }
        d = std::move(f);
    }
    d->name = path;
    return d;
}

std::string guest_string(uint32_t va, size_t max) {
    std::string s;
    for (size_t i = 0; i < max; i++) {
        char c = (char)r8(va + (uint32_t)i);
        if (!c) break;
        s += c;
    }
    return s;
}

}  // namespace

void ios_execute(uint32_t request_pa) {
    g_current_pa = request_pa;
    Request q{p2v(request_pa), 0, 0};
    q.cmd = r32(q.addr);
    q.fd = (int32_t)r32(q.addr + 8);
    int32_t result = IPC_EINVAL;
    bool reply = true;
    Device* d = nullptr;
    if (q.cmd != OPEN) {
        auto it = g_fds.find(q.fd);
        d = it == g_fds.end() ? nullptr : it->second.get();
    }
    switch (q.cmd) {
    case OPEN: {
        std::string path = guest_string(p2v(q.arg(0)));
        auto dev = make_device(path, q.arg(1));
        if (!dev) { result = g_open_error; log("ios", "open %s -> %d (not found)", path.c_str(), result); break; }
        result = dev->open(q.arg(1));
        if (result >= 0) {
            result = g_next_fd++;
            g_fds[result] = std::move(dev);
        }
        log("ios", "open %s (mode %u) -> %d", path.c_str(), q.arg(1), result);
        break;
    }
    case CLOSE:
        if (d) { result = d->close(); g_fds.erase(q.fd); }
        break;
    case READ: if (d) result = d->read(p2v(q.arg(0)), q.arg(1)); break;
    case WRITE: if (d) result = d->write(p2v(q.arg(0)), q.arg(1)); break;
    case SEEK: if (d) result = d->seek((int32_t)q.arg(0), q.arg(1)); break;
    case IOCTL:
        if (d) reply = d->ioctl(q.arg(0), {p2v(q.arg(1)), q.arg(2)}, {p2v(q.arg(3)), q.arg(4)}, result);
        break;
    case IOCTLV:
        if (d) {
            uint32_t n_in = q.arg(1), n_io = q.arg(2), vec = p2v(q.arg(3));
            std::vector<Vec> in, io;
            for (uint32_t i = 0; i < n_in + n_io; i++) {
                Vec v{r32(vec + i * 8) ? p2v(r32(vec + i * 8)) : 0, r32(vec + i * 8 + 4)};
                (i < n_in ? in : io).push_back(v);
            }
            reply = d->ioctlv(q.arg(0), in, io, result);
        }
        break;
    default: log("ios", "unknown IPC command %u", q.cmd); break;
    }
    if (!d && q.cmd != OPEN) log("ios", "cmd %u on bad fd %d", q.cmd, q.fd);
    if (!reply) return;
    w32(q.addr + 4, (uint32_t)result);
    w32(q.addr + 8, q.cmd);
    w32(q.addr + 0, 8);
    ios_reply(request_pa);
}

void ios_poll() {
    if (g_deferred.empty()) return;
    uint64_t now = timebase();
    for (size_t i = 0; i < g_deferred.size();) {
        if (now >= g_deferred[i].at) {
            Deferred d = g_deferred[i];
            g_deferred.erase(g_deferred.begin() + (ptrdiff_t)i);
            complete(d.pa, d.result);
        } else {
            i++;
        }
    }
}

}  // namespace rt
