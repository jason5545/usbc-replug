// SPDX-License-Identifier: Apache-2.0
//
// hpmctl: talk to the USB-C port controllers of an Apple Silicon Mac and make a
// port "start over" (a software unplug/replug) without touching the cable.
//
// It uses AppleHPMLib.plugin (an IOCFPlugIn shipped inside AppleHPM.kext) to read
// the registers of a port's Type-C/PD controller (a TI TPS6598x-family part,
// "sn201202x" on M5-generation Macs) and to issue 4CC host-interface commands.
// The plugin interface definition and calling convention come from
// AsahiLinux/macvdmtool, which is based on osy/ThunderboltPatcher:
//   Copyright (C) 2019 osy86. All rights reserved.
//   Copyright (C) 2021 The Asahi Linux Contributors
//
// Needs root: AppleHPMUserClient::initWithTask only accepts a root client or one
// holding the com.apple.USBCEntitlement entitlement (see docs/how-it-works.md).
//
// Usage:
//   hpmctl list                         list every controller, its port, mode and
//                                       status registers (read-only)
//   hpmctl disc <port> [seconds]        send DISC: the port disconnects for N
//                                       seconds (default 2, 1-10), then reconnects.
//                                       Send "cmd <port> LOCK" first, or the
//                                       firmware answers !CMD.
//   hpmctl cmd  <port> <4CC> [hexdata]  send an allow-listed 4CC
//                                       (DISC HRST CRST Gaid GAID LOCK);
//                                       LOCK automatically carries the unlock key
//   <port> is an IORegistry port name such as Port-USB-C@2.
//
// Safety: only ports whose type is "USB-C" are accepted; a port the Mac is
// drawing power from (it has a WinningPowerSourceOption) is refused; DISC with
// 0 seconds is refused (TI defines 0 as "never reconnect").

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

#define kAppleHPMLibType                                                                           \
    CFUUIDGetConstantUUIDWithBytes(kCFAllocatorDefault, 0x12, 0xA1, 0xDC, 0xCF, 0xCF, 0x7A, 0x47,  \
                                   0x75, 0xBE, 0xE5, 0x9C, 0x43, 0x19, 0xF4, 0xCD, 0x2B)
#define kAppleHPMLibInterface                                                                      \
    CFUUIDGetConstantUUIDWithBytes(kCFAllocatorDefault, 0xC1, 0x3A, 0xCD, 0xD9, 0x20, 0x9E, 0x4B,  \
                                   0x01, 0xB7, 0xBE, 0xE0, 0x5C, 0xD8, 0x83, 0xC7, 0xB1)

typedef struct {
    IUNKNOWN_C_GUTS;
    uint16_t field_20;
    uint16_t field_22;
    IOReturn (*Read)(void *, uint64_t chipAddr, uint8_t dataAddr, void *buffer, uint64_t maxLen,
                     uint32_t flags, uint64_t *readLen);
    IOReturn (*Write)(void *, uint64_t chipAddr, uint8_t dataAddr, const void *buffer,
                      uint64_t len, uint32_t flags);
    IOReturn (*Command)(void *, uint64_t chipAddr, uint32_t cmd, uint32_t flags);
    IOReturn (*field_40)(void);
    IOReturn (*field_48)(void);
    IOReturn (*field_50)(void);
} AppleHPMLib;

static const uint8_t REG_MODE = 0x03, REG_CMD1 = 0x08, REG_DATA1 = 0x09, REG_STATUS = 0x1a,
                     REG_POWER_STATUS = 0x3f;

static std::string cfstr(CFTypeRef v)
{
    if (!v || CFGetTypeID(v) != CFStringGetTypeID())
        return "";
    char buf[256];
    if (!CFStringGetCString((CFStringRef)v, buf, sizeof buf, kCFStringEncodingUTF8))
        return "";
    return buf;
}

static std::string prop(io_registry_entry_t e, const char *key)
{
    CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntryCreateCFProperty(e, k, nullptr, 0);
    CFRelease(k);
    std::string s = cfstr(v);
    if (v)
        CFRelease(v);
    return s;
}

static long propNum(io_registry_entry_t e, const char *key, long def = -1)
{
    CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntryCreateCFProperty(e, k, nullptr, 0);
    CFRelease(k);
    long out = def;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID())
        CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &out);
    if (v)
        CFRelease(v);
    return out;
}

// Does e or anything below it carry this property?
static bool subtreeHasProp(io_registry_entry_t e, const char *key)
{
    CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntrySearchCFProperty(e, kIOServicePlane, k, nullptr,
                                                  kIORegistryIterateRecursively);
    CFRelease(k);
    if (v) {
        CFRelease(v);
        return true;
    }
    return false;
}

struct Port {
    std::string name, type;
    bool powerIn = false;
    std::string connActive;
    io_registry_entry_t entry = 0;
};

struct Chip {
    io_service_t hpm = 0; // the AppleHPM service that publishes IOCFPlugInTypes
    long rid = -1;
    std::vector<Port> ports;
};

static void collectPorts(io_registry_entry_t e, std::vector<Port> &out, int depth)
{
    io_iterator_t it;
    if (IORegistryEntryGetChildIterator(e, kIOServicePlane, &it) != KERN_SUCCESS)
        return;
    io_registry_entry_t c;
    while ((c = IOIteratorNext(it))) {
        std::string pd = prop(c, "PortDescription");
        if (!pd.empty() && prop(c, "PortTypeDescription").size()) {
            Port p;
            p.name = pd;
            p.type = prop(c, "PortTypeDescription");
            p.powerIn = subtreeHasProp(c, "WinningPowerSourceOption");
            CFTypeRef ca = IORegistryEntryCreateCFProperty(c, CFSTR("ConnectionActive"), nullptr, 0);
            p.connActive = (ca == kCFBooleanTrue) ? "Yes" : "No";
            if (ca)
                CFRelease(ca);
            p.entry = c;
            out.push_back(p);
            continue; // keep the reference
        }
        if (depth < 3)
            collectPorts(c, out, depth + 1);
        IOObjectRelease(c);
    }
    IOObjectRelease(it);
}

static std::vector<Chip> findChips()
{
    std::vector<Chip> chips;
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("AppleHPM"), &it) !=
        KERN_SUCCESS)
        return chips;
    io_service_t s;
    while ((s = IOIteratorNext(it))) {
        Chip c;
        c.hpm = s;
        c.rid = propNum(s, "RID");
        collectPorts(s, c.ports, 0);
        chips.push_back(c);
    }
    IOObjectRelease(it);
    return chips;
}

struct HPM {
    IOCFPlugInInterface **plugin = nullptr;
    AppleHPMLib **dev = nullptr;

    bool open(io_service_t s)
    {
        SInt32 score;
        IOReturn r = IOCreatePlugInInterfaceForService(s, kAppleHPMLibType, kIOCFPlugInInterfaceID,
                                                       &plugin, &score);
        if (r != kIOReturnSuccess) {
            fprintf(stderr, "IOCreatePlugInInterfaceForService failed: 0x%x (run as root)\n", r);
            return false;
        }
        if ((*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kAppleHPMLibInterface),
                                      (LPVOID *)&dev) != S_OK) {
            fprintf(stderr, "QueryInterface failed\n");
            return false;
        }
        return true;
    }
    ~HPM()
    {
        if (plugin)
            IODestroyPlugInInterface(plugin);
    }
    IOReturn read(uint8_t reg, std::vector<uint8_t> &out)
    {
        out.assign(64, 0);
        uint64_t n = 0;
        IOReturn r = (*dev)->Read(dev, 0, reg, out.data(), 64, 0, &n);
        out.resize(r == 0 ? n : 0);
        return r;
    }
    IOReturn write(uint8_t reg, const std::vector<uint8_t> &v)
    {
        return (*dev)->Write(dev, 0, reg, v.data(), v.size(), 0);
    }
    // Returns -1 on an IOKit failure, otherwise the low nibble of DATA1 byte 0 (0 = success).
    int command(uint32_t cc, const std::vector<uint8_t> &data, IOReturn *ior)
    {
        if (!data.empty()) {
            IOReturn w = write(REG_DATA1, data);
            if (w) {
                *ior = w;
                return -1;
            }
        }
        *ior = (*dev)->Command(dev, 0, cc, 0);
        if (*ior)
            return -1;
        std::vector<uint8_t> r;
        if (read(REG_DATA1, r) || r.empty())
            return -1;
        return r[0] & 0xf;
    }
};

static std::string hex(const std::vector<uint8_t> &v, size_t max = 16)
{
    std::string s;
    char b[4];
    for (size_t i = 0; i < v.size() && i < max; i++) {
        snprintf(b, sizeof b, "%02x", v[i]);
        s += b;
        if (i + 1 < v.size() && i + 1 < max)
            s += ' ';
    }
    return s;
}

static std::string ascii4(const std::vector<uint8_t> &v)
{
    std::string s;
    for (size_t i = 0; i < 4 && i < v.size(); i++)
        s += (v[i] >= 32 && v[i] < 127) ? (char)v[i] : '.';
    return s;
}

static uint32_t le32(const std::vector<uint8_t> &v)
{
    uint32_t x = 0;
    for (size_t i = 0; i < 4 && i < v.size(); i++)
        x |= (uint32_t)v[i] << (8 * i);
    return x;
}

static void dumpChip(Chip &c)
{
    printf("RID %ld:", c.rid);
    for (auto &p : c.ports)
        printf(" %s (%s, ConnectionActive=%s%s)", p.name.c_str(), p.type.c_str(),
               p.connActive.c_str(), p.powerIn ? ", Mac is drawing power here" : "");
    printf("\n");
    HPM h;
    if (!h.open(c.hpm))
        return;
    std::vector<uint8_t> v;
    if (!h.read(REG_MODE, v))
        printf("  0x03 mode     = \"%s\"\n", ascii4(v).c_str());
    if (!h.read(REG_STATUS, v))
        printf("  0x1a status   = 0x%08x  [%s]  plug=%u conn_state=%u\n", le32(v), hex(v).c_str(),
               le32(v) & 1, (le32(v) >> 1) & 7);
    if (!h.read(REG_POWER_STATUS, v))
        printf("  0x3f pwr_stat = [%s]  conn=%u source_sink=%u typec_current=%u\n",
               hex(v).c_str(), v.size() ? v[0] & 1 : 0, v.size() ? (v[0] >> 1) & 1 : 0,
               v.size() ? (v[0] >> 2) & 3 : 0);
}

static Chip *findByPort(std::vector<Chip> &chips, const std::string &name, Port **pp)
{
    for (auto &c : chips)
        for (auto &p : c.ports)
            if (p.name == name) {
                *pp = &p;
                return &c;
            }
    return nullptr;
}

static bool safeTarget(Chip *c, Port *p, const std::string &name)
{
    if (!c) {
        fprintf(stderr, "no such port: %s (see `hpmctl list`)\n", name.c_str());
        return false;
    }
    if (p->type != "USB-C") {
        fprintf(stderr, "refused: %s is %s; only USB-C ports are allowed\n", name.c_str(),
                p->type.c_str());
        return false;
    }
    for (auto &q : c->ports)
        if (q.powerIn) {
            fprintf(stderr, "refused: the Mac is drawing power from %s\n", q.name.c_str());
            return false;
        }
    return true;
}

static uint32_t cc4(const char *s)
{
    // Same byte order as a C multi-character constant, as macvdmtool and AppleHPM use:
    // 'DISC' = 0x44495343
    return ((uint32_t)s[0] << 24) | ((uint32_t)s[1] << 16) | ((uint32_t)s[2] << 8) | (uint32_t)s[3];
}

static uint32_t unlockKey()
{
    // As in macvdmtool: the first four characters of the IOPlatformExpertDevice name
    // (e.g. J716cAP -> 'J716').
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault,
                                                 IOServiceMatching("IOPlatformExpertDevice"));
    io_name_t n = {0};
    if (s) {
        IORegistryEntryGetName(s, n);
        IOObjectRelease(s);
    }
    return ((uint32_t)n[0] << 24) | ((uint32_t)n[1] << 16) | ((uint32_t)n[2] << 8) | (uint32_t)n[3];
}

// Send one 4CC, then poll `polls` times every 0.25 s. Returns 0 when the command succeeded.
static int runCmd(Chip *c, const char *cc, const std::vector<uint8_t> &data, int polls = 24)
{
    HPM h;
    if (!h.open(c->hpm))
        return 2;
    std::vector<uint8_t> before;
    h.read(REG_STATUS, before);
    IOReturn ior = 0;
    int res = h.command(cc4(cc), data, &ior);
    std::vector<uint8_t> cmdreg;
    h.read(REG_CMD1, cmdreg);
    printf("4CC %s data=[%s] -> IOReturn=0x%x result=%d cmd1=\"%s\" [%s]\n", cc,
           hex(data).c_str(), ior, res, ascii4(cmdreg).c_str(), hex(cmdreg, 4).c_str());
    printf("  status before=0x%08x plug=%u\n", le32(before), le32(before) & 1);
    bool dropped = false;
    for (int i = 0; i < polls; i++) {
        usleep(250000);
        std::vector<uint8_t> st, ps, md;
        IOReturn r1 = h.read(REG_STATUS, st);
        h.read(REG_POWER_STATUS, ps);
        h.read(REG_MODE, md);
        if (r1) {
            printf("  t+%.2fs read failed 0x%x\n", (i + 1) * 0.25, r1);
            continue;
        }
        if (!(le32(st) & 1))
            dropped = true;
        printf("  t+%.2fs mode=\"%s\" status=0x%08x plug=%u pwr_stat[0]=0x%02x\n", (i + 1) * 0.25,
               ascii4(md).c_str(), le32(st), le32(st) & 1, ps.size() ? ps[0] : 0);
    }
    printf("  %s\n", dropped ? "saw plug=0 (disconnected)" : "no disconnect seen");
    return (ior == 0 && res == 0) ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr,
                "usage: hpmctl list | disc <port> [seconds] | cmd <port> <4CC> [hexdata]\n");
        return 64;
    }
    std::string op = argv[1];
    auto chips = findChips();
    if (chips.empty()) {
        fprintf(stderr, "no AppleHPM service found\n");
        return 2;
    }
    if (op == "list") {
        for (auto &c : chips)
            dumpChip(c);
        return 0;
    }
    if ((op == "disc" || op == "cmd") && argc >= 3) {
        Port *p = nullptr;
        Chip *c = findByPort(chips, argv[2], &p);
        if (!safeTarget(c, p, argv[2]))
            return 3;
        if (op == "disc") {
            int sec = argc >= 4 ? atoi(argv[3]) : 2;
            if (sec < 1 || sec > 10) {
                fprintf(stderr, "seconds must be 1-10 (0 would never reconnect)\n");
                return 64;
            }
            return runCmd(c, "DISC", {(uint8_t)sec});
        }
        if (argc < 4 || strlen(argv[3]) != 4) {
            fprintf(stderr, "a 4CC is exactly four characters\n");
            return 64;
        }
        // Allow-list: only commands about reconnecting or unlocking; nothing that writes firmware.
        static const std::set<std::string> allow = {"DISC", "HRST", "CRST", "Gaid", "GAID", "LOCK"};
        if (!allow.count(argv[3])) {
            fprintf(stderr, "refused: %s is not allowed (DISC HRST CRST Gaid GAID LOCK)\n",
                    argv[3]);
            return 64;
        }
        if (std::string(argv[3]) == "LOCK") {
            uint32_t k = unlockKey();
            printf("LOCK key = '%c%c%c%c'\n", k >> 24, (k >> 16) & 0xff, (k >> 8) & 0xff, k & 0xff);
            return runCmd(c, "LOCK",
                          {(uint8_t)k, (uint8_t)(k >> 8), (uint8_t)(k >> 16), (uint8_t)(k >> 24)},
                          2);
        }
        std::vector<uint8_t> data;
        if (argc >= 5) {
            std::string hx = argv[4];
            for (size_t i = 0; i + 1 < hx.size(); i += 2)
                data.push_back((uint8_t)strtoul(hx.substr(i, 2).c_str(), nullptr, 16));
        }
        if (std::string(argv[3]) == "DISC" && (data.empty() || data[0] == 0)) {
            fprintf(stderr, "refused: DISC data must not be 0 (never reconnect)\n");
            return 64;
        }
        return runCmd(c, argv[3], data);
    }
    fprintf(stderr, "bad arguments\n");
    return 64;
}
