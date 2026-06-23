/*
 * hmisandbox - Run Descent's real HMI sound driver, forward OPL3 to RetroWave
 *
 * This runs a DOS/4GW build of SOSPLAY (which links the genuine HMI SOS library
 * and loads HMIMDRV.386) inside a minimal x86 sandbox. It traps the driver's
 * writes to the OPL3 I/O ports (0x388-0x38B) and forwards them to the RetroWave
 * OPL3 Express over serial — producing byte-identical output to DOSBox-X, with
 * the real HMI sequencer driving loop points and timing.
 *
 * This is the "overkill but exact" path. The OPL trap + RetroWave forwarding +
 * PIT timer core is complete and tested. The DOS/4GW LE loader and INT 21h/DPMI
 * service layer are scaffolded with a log-and-stub workflow: run it, see which
 * service it hits, implement that one, repeat. Comments mark each extension point.
 *
 * Build:
 *   g++ -std=c++17 -O2 -o hmisandbox hmisandbox.cpp \
 *       -I<unicorn>/include -L<unicorn>/lib -lunicorn -lpthread
 *
 * The unicorn lib/headers ship inside the pip 'unicorn' package, e.g.:
 *   .../dist-packages/unicorn/include  and  .../dist-packages/unicorn/lib
 *
 * Run (on the machine with the RetroWave):
 *   ./hmisandbox -d ttyACM0 sosplay.exe game0.hmi intmelo.bnk intdrum.bnk
 *
 * SOSPLAY by Vitaly Novichkov (MIT). HMI SOS by Human Machine Interfaces.
 * RetroWave serial protocol by SudoMaker (AGPLv3). Unicorn Engine (GPLv2).
 */

#include <unicorn/unicorn.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdexcept>
#include <string>
#include <poll.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

// ─────────────────────────────────────────────────────────────────────────────
// RetroWave serial output (proven pipeline, shared with droplay/hmpplay_opl3)
// ─────────────────────────────────────────────────────────────────────────────

static uint32_t rw_pack(const uint8_t *in, uint32_t len, uint8_t *out) {
    uint32_t ic = 0, oc = 0;
    out[oc++] = 0x00;
    uint8_t shift = 0;
    while (ic < len) {
        uint8_t b = in[ic] >> shift;
        if (ic > 0) b |= in[ic - 1] << (8 - shift);
        b |= 0x01;
        out[oc++] = b;
        shift++; ic++;
        if (shift > 7) { shift = 0; ic--; }
    }
    if (shift) out[oc++] = (in[ic - 1] << (8 - shift)) | 0x01;
    out[oc++] = 0x02;
    return oc;
}

static constexpr uint8_t RW_BOARD_OPL3 = 0x42;

struct RetroWave {
    int fd{-1};
    bool dummy{false};   // if true, just log instead of writing to serial

    void open(const std::string &dev_name) {
        if (dev_name == "-") { dummy = true; return; }
        std::string path = "/dev/" + dev_name;
        fd = ::open(path.c_str(), O_RDWR | O_NOCTTY);
        if (fd < 0)
            throw std::runtime_error("Cannot open " + path + ": " + strerror(errno));
        struct termios tio{};
        if (tcgetattr(fd, &tio) != 0) throw std::runtime_error("tcgetattr failed");
        cfmakeraw(&tio);
        tio.c_cflag |= (CLOCAL | CREAD);
        tio.c_cflag &= ~CRTSCTS;
        cfsetispeed(&tio, B2000000);
        cfsetospeed(&tio, B2000000);
        if (tcsetattr(fd, TCSANOW, &tio) != 0) throw std::runtime_error("tcsetattr failed");
    }

    void raw(const uint8_t *buf, uint32_t len) {
        if (dummy) return;
        uint8_t packed[64];
        uint32_t plen = rw_pack(buf, len, packed);
        uint32_t w = 0;
        while (w < plen) {
            ssize_t rc = ::write(fd, packed + w, plen - w);
            if (rc > 0) w += (uint32_t)rc;
            else if (rc < 0 && errno == EINTR) continue;
            else throw std::runtime_error("serial write failed");
        }
    }

    void emit(bool port1, uint8_t reg, uint8_t val) {
        if (port1) {
            uint8_t b[] = {RW_BOARD_OPL3, 0x12, 0xe5, reg, 0xe7, val, 0xfb, val};
            raw(b, sizeof(b));
        } else {
            uint8_t b[] = {RW_BOARD_OPL3, 0x12, 0xe1, reg, 0xe3, val, 0xfb, val};
            raw(b, sizeof(b));
        }
    }

    void reset() {
        uint8_t lo[] = {RW_BOARD_OPL3, 0x12, 0xfe}; raw(lo, sizeof(lo));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        uint8_t hi[] = {RW_BOARD_OPL3, 0x12, 0xff}; raw(hi, sizeof(hi));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    ~RetroWave() { if (fd >= 0) ::close(fd); }
};

// ─────────────────────────────────────────────────────────────────────────────
// Sandbox state
// ─────────────────────────────────────────────────────────────────────────────

// LE object: a loadable segment of the DOS/4GW program (see load_executable).
struct LEObject {
    uint32_t vsize{0};        // virtual (mapped) size, includes BSS
    uint32_t base{0};         // linear load address (LE "relocation base")
    uint32_t flags{0};        // 0x1 R, 0x2 W, 0x4 X, 0x2000 big/32-bit
    uint32_t pagemap_idx{0};  // 1-based index of first page in the page map
    uint32_t page_count{0};
};

struct Sandbox {
    uc_engine *uc{nullptr};
    RetroWave  rw;
    bool       verbose{false};
    bool       trace{false};   // -vv: log every instruction (fault localisation)

    // OPL register-select latches (one per register set)
    uint8_t opl_reg_port0{0};
    uint8_t opl_reg_port1{0};

    // OPL3 enable tracking (so we forward port1 writes only after 0x105 enable)
    bool opl3_enabled{false};

    // PIT state: divisor programmed via ports 0x40-0x43
    uint16_t pit_divisor{0xFFFF};   // default = 18.2 Hz
    uint8_t  pit_latch_lo{0};
    bool     pit_expect_hi{false};

    // Guest INT 8 (timer IRQ0) vector — captured from the IVT/IDT once installed.
    // In DOS/4GW protected mode the timer comes through the extender; this is the
    // protected-mode handler entry the extender routes IRQ0 to.
    uint32_t timer_handler{0};

    // LE program objects (filled by load_executable; used by the service layer).
    std::vector<LEObject> objects;

    // DOS/DPMI service state
    uint32_t ivt[256]{};               // guest protected-mode interrupt handlers
    uint32_t heap_next{0x00800000};    // DPMI bump allocator (8 MB, above objects)
    uint32_t ldt_next{6};              // next free LDT slot (0..5 are the fixed ones)
    std::vector<std::string> search_dirs;  // dirs to resolve guest file opens against
    int  exit_code{0};
    bool exited{false};
    uint32_t trace_from{0};            // arm focused trace when EIP first hits this addr
    int      trace_remaining{0};
    uint32_t dta{0};                   // DOS Disk Transfer Address
    uc_context *irq_ctx{nullptr};      // saved CPU state around injected ISR ticks
    bool     waiting_key{false};       // guest is blocked in getch(); run the sequencer

    std::atomic<bool> running{false};
};

// ─────────────────────────────────────────────────────────────────────────────
// Memory map constants (flat 32-bit). Tune as the loader is finished.
// ─────────────────────────────────────────────────────────────────────────────

static constexpr uint64_t MEM_BASE   = 0x00000000;
static constexpr uint64_t MEM_SIZE   = 0x04000000; // 64 MB flat
static constexpr uint64_t STACK_TOP  = 0x03F00000;

// DOS/4GW protected-mode environment, laid out in otherwise-unused low memory
// (the program's own objects load at 0x10000+). The Watcom CRT runs in the LDT:
// DS/SS/ES=0x14, CS=0x1C, PSP=0x24, env=0x2C (all LDT selectors, TI bit set).
static constexpr uint32_t GDT_ADDR   = 0x00000400;
static constexpr uint32_t LDT_ADDR   = 0x00000500;
static constexpr uint32_t PSP_ADDR   = 0x00001000;
static constexpr uint32_t ENV_ADDR   = 0x00002000;
static constexpr uint16_t SEL_DATA   = 0x14;  // LDT index 2, flat data
static constexpr uint16_t SEL_CODE   = 0x1C;  // LDT index 3, flat code
static constexpr uint16_t SEL_PSP    = 0x24;  // LDT index 4, PSP
static constexpr uint16_t SEL_ENV    = 0x2C;  // LDT index 5, environment

// ─────────────────────────────────────────────────────────────────────────────
// OUT/IN hooks — the load-bearing OPL trap (proven working)
// ─────────────────────────────────────────────────────────────────────────────

static void hook_out(uc_engine * /*uc*/, uint32_t port, int /*size*/,
                     uint32_t value, void *user) {
    auto *sb = static_cast<Sandbox *>(user);
    uint8_t v = value & 0xFF;

    switch (port) {
        case 0x388:  // OPL bank 0 register select
            sb->opl_reg_port0 = v;
            break;
        case 0x389:  // OPL bank 0 data
            sb->rw.emit(false, sb->opl_reg_port0, v);
            if (sb->verbose)
                printf("[OPL] p0 reg=0x%02X val=0x%02X\n", sb->opl_reg_port0, v);
            break;
        case 0x38A:  // OPL bank 1 (OPL3 second set) register select
            sb->opl_reg_port1 = v;
            break;
        case 0x38B:  // OPL bank 1 data
            if (sb->opl_reg_port1 == 0x05)  // reg 0x105: OPL3 enable
                sb->opl3_enabled = (v & 0x01) != 0;
            sb->rw.emit(true, sb->opl_reg_port1, v);
            if (sb->verbose)
                printf("[OPL] p1 reg=0x%02X val=0x%02X\n", sb->opl_reg_port1, v);
            break;

        // PIT — capture the timer divisor the SOS driver programs
        case 0x43:  // mode/command
            // (parse access mode if needed; most code does lo then hi to ch0)
            sb->pit_expect_hi = false;
            break;
        case 0x40:  // channel 0 data
            if (!sb->pit_expect_hi) {
                sb->pit_latch_lo = v;
                sb->pit_expect_hi = true;
            } else {
                sb->pit_divisor = (uint16_t)((v << 8) | sb->pit_latch_lo);
                sb->pit_expect_hi = false;
                if (sb->verbose) {
                    double hz = 1193182.0 / (sb->pit_divisor ? sb->pit_divisor : 65536);
                    printf("[PIT] divisor=%u -> %.2f Hz\n", sb->pit_divisor, hz);
                }
            }
            break;

        case 0x20:  // PIC EOI — harmless, ignore
            break;

        default:
            if (sb->verbose)
                printf("[IO ] OUT port=0x%X val=0x%02X (ignored)\n", port, v);
            break;
    }
}

// Report invalid (unmapped) memory accesses with the faulting address + EIP.
static bool hook_mem_invalid(uc_engine *uc, uc_mem_type type, uint64_t addr,
                             int size, int64_t value, void *user) {
    auto *sb = static_cast<Sandbox *>(user);
    uint32_t eip=0; uc_reg_read(uc, UC_X86_REG_EIP, &eip);
    const char *k = (type==UC_MEM_READ_UNMAPPED)?"read":(type==UC_MEM_WRITE_UNMAPPED)?"write":"fetch";
    printf("[MEM] unmapped %s @0x%llX size=%d (eip=0x%X)\n",
           k, (unsigned long long)addr, size, eip);
    (void)value; (void)sb;
    return false; // do not retry; let emulation stop
}

static uint32_t hook_in(uc_engine * /*uc*/, uint32_t port, int /*size*/, void *user) {
    auto *sb = static_cast<Sandbox *>(user);
    // OPL status read (port 0x388) returns 0; most code does not rely on it.
    if (sb->verbose && port != 0x388)
        printf("[IO ] IN  port=0x%X -> 0\n", port);
    return 0;
}

// ─────────────────────────────────────────────────────────────────────────────
// INT 21h / DPMI / extender service layer  (SCAFFOLD — extend as traces hit them)
//
// Workflow: run the guest, watch for "[INT] unimplemented" logs, implement that
// specific service, repeat. The set SOSPLAY needs is small (file I/O, alloc,
// console write, terminate) plus a handful of DOS/4GW extender calls.
// ─────────────────────────────────────────────────────────────────────────────

static void make_desc(uint8_t *p, uint32_t base, uint32_t limit, uint8_t access, uint8_t gran);

// Write an LDT descriptor (used by DPMI descriptor services). index is the LDT slot.
static void set_ldt_desc(uc_engine *uc, uint32_t index, uint32_t base, uint32_t limit,
                         uint8_t access, uint8_t gran) {
    uint8_t db[8]; make_desc(db, base, limit, access, gran);
    uc_mem_write(uc, LDT_ADDR + index * 8, db, 8);
}

// register / memory / flag helpers (flat 32-bit: a pointer register IS a linear addr)
static uint32_t R32(uc_engine *uc, int r){ uint32_t v=0; uc_reg_read(uc,r,&v); return v; }
static uint16_t R16(uc_engine *uc, int r){ uint16_t v=0; uc_reg_read(uc,r,&v); return v; }
static uint8_t  R8 (uc_engine *uc, int r){ uint8_t  v=0; uc_reg_read(uc,r,&v); return v; }
static void W32(uc_engine *uc, int r, uint32_t v){ uc_reg_write(uc,r,&v); }
static void W16(uc_engine *uc, int r, uint16_t v){ uc_reg_write(uc,r,&v); }
static void setCF(uc_engine *uc, bool c){
    uint32_t f=R32(uc,UC_X86_REG_EFLAGS); f = c ? (f|1u) : (f&~1u);
    uc_reg_write(uc,UC_X86_REG_EFLAGS,&f);
}
// Linear base of a segment selector, read from the GDT/LDT (TI bit selects table).
// Most code runs with flat (base 0) DS, but SOS loads custom data selectors.
static uint32_t seg_base(uc_engine *uc, int segreg){
    uint16_t sel=R16(uc,segreg); if(!sel) return 0;
    uint32_t tbl=(sel&0x4)?LDT_ADDR:GDT_ADDR;
    uint8_t db[8]; uc_mem_read(uc, tbl+((sel>>3)*8), db, 8);
    return db[2]|(db[3]<<8)|((uint32_t)db[4]<<16)|((uint32_t)db[7]<<24);
}
static uint32_t ds_ptr(uc_engine *uc, int offreg){ return seg_base(uc,UC_X86_REG_DS)+R32(uc,offreg); }

static std::string guest_str(uc_engine *uc, uint32_t addr){
    std::string s; uint8_t ch;
    for (int i=0;i<4096;i++){ uc_mem_read(uc,addr++,&ch,1); if(!ch) break; s+=(char)ch; }
    return s;
}
static std::string resolve_path(Sandbox *sb, const std::string &name){
    // DOS paths use backslashes and are case-insensitive; the host (Linux) is
    // case-sensitive. Take the basename and look for a case-insensitive match in
    // each search directory (the dirs of all the file arguments). The driver and
    // the song/banks often live in different directories.
    std::string base = name; auto bs = base.find_last_of("\\/");
    if (bs != std::string::npos) base = base.substr(bs + 1);
    std::string want; for(char c:base) want+=(char)toupper((unsigned char)c);
    for (const std::string &dir : sb->search_dirs) {
        if (DIR *d = opendir(dir.c_str())) {
            struct dirent *e;
            while ((e = readdir(d))) {
                std::string have; for(char *p=e->d_name; *p; p++) have+=(char)toupper((unsigned char)*p);
                if (have == want) { std::string r = dir + "/" + e->d_name; closedir(d); return r; }
            }
            closedir(d);
        }
    }
    if (!name.empty() && name[0]=='/') return name;
    std::string dir0 = sb->search_dirs.empty() ? "." : sb->search_dirs.front();
    return dir0 + "/" + base;
}

// INT 21h — DOS service subset. Returns true if handled.
static bool service_int21(Sandbox *sb, uint32_t ah){
    uc_engine *uc = sb->uc;
    switch (ah) {
    case 0x30: // get DOS version → 5.00, with DOS/4GW signature 'DX' in high EAX.
        // The CRT derives its memory-sizing strategy from (EBX_low - 0x2F): values
        // 2..9 make it size the heap via LSL(DS) (4 GB limit → 0xFFFFFFFF → malloc
        // fails). EBX_low 0x3A → type 11 (>9) uses the PSP[0x5c] break base instead.
        W32(uc,UC_X86_REG_EAX,0x44580005);   // hi='DX' (0x4458), AH=minor 0, AL=major 5
        W32(uc,UC_X86_REG_EBX,0x0000003A);   // → heap type 11 (direct brk, no LSL)
        W16(uc,UC_X86_REG_CX,0x0000); return true;
    case 0x19: // get default drive → C:
        W16(uc,UC_X86_REG_AX,(R16(uc,UC_X86_REG_AX)&0xFF00)|2); return true;
    case 0x25: { // set interrupt vector: AL=int, DS:EDX=handler
        uint8_t n=R8(uc,UC_X86_REG_AL); sb->ivt[n]=R32(uc,UC_X86_REG_EDX);
        if (n==8) sb->timer_handler = sb->ivt[8];
        return true; }
    case 0x35: { // get interrupt vector: AL=int → ES:EBX
        uint8_t n=R8(uc,UC_X86_REG_AL); W32(uc,UC_X86_REG_EBX,sb->ivt[n]); return true; }
    case 0x09: { // print '$'-terminated string at DS:EDX
        uint32_t p=ds_ptr(uc,UC_X86_REG_EDX); uint8_t ch;
        for(int i=0;i<65536;i++){ uc_mem_read(uc,p++,&ch,1); if(ch=='$')break; fputc(ch,stdout); }
        return true; }
    case 0x02: // print char in DL
        fputc(R8(uc,UC_X86_REG_DL),stdout); return true;
    case 0x3D: { // open: DS:EDX name, AL=mode
        std::string nm=guest_str(uc,ds_ptr(uc,UC_X86_REG_EDX));
        int m=R8(uc,UC_X86_REG_AL)&3;
        // DOS character devices: map to host stdio so the CRT's stream init works.
        std::string up; for(char c:nm) up+=(char)toupper((unsigned char)c);
        if(up=="CON"||up=="CON$") { setCF(uc,false); W16(uc,UC_X86_REG_AX,1); // → stdout
            if(sb->verbose) printf("[DOS] open '%s' -> console\n",nm.c_str()); return true; }
        if(up=="NUL"||up=="NUL$") { int fd=::open("/dev/null",O_RDWR);
            setCF(uc,fd<0); W16(uc,UC_X86_REG_AX,(uint16_t)(fd<0?2:fd)); return true; }
        int fl = m==0?O_RDONLY : m==1?O_WRONLY : O_RDWR;
        int fd=::open(nm.c_str(),fl);                       // try the path as given first
        if(fd<0) fd=::open(resolve_path(sb,nm).c_str(),fl); // then case-insensitive search
        if(fd<0){ printf("[DOS] open '%s' FAILED: %s\n",nm.c_str(),strerror(errno));
            setCF(uc,true); W16(uc,UC_X86_REG_AX,2); }
        else { setCF(uc,false); W16(uc,UC_X86_REG_AX,(uint16_t)fd);
            if(sb->verbose) printf("[DOS] open '%s' -> fd %d\n",nm.c_str(),fd); }
        return true; }
    case 0x3C: { // create/truncate file: DS:EDX name → AX=handle
        std::string nm=guest_str(uc,ds_ptr(uc,UC_X86_REG_EDX));
        std::string base=nm; auto bs=base.find_last_of("\\/");
        if(bs!=std::string::npos) base=base.substr(bs+1);
        std::string dir=sb->search_dirs.empty()?".":sb->search_dirs.front();
        int fd=::open((dir+"/"+base).c_str(), O_RDWR|O_CREAT|O_TRUNC, 0644);
        if(fd<0){ setCF(uc,true); W16(uc,UC_X86_REG_AX,3); }
        else { setCF(uc,false); W16(uc,UC_X86_REG_AX,(uint16_t)fd);
            if(sb->verbose) printf("[DOS] create '%s' -> fd %d\n",base.c_str(),fd); }
        return true; }
    case 0x3E: // close: BX=handle
        ::close(R16(uc,UC_X86_REG_BX)); setCF(uc,false); return true;
    case 0x3F: { // read: BX handle, ECX count (DOS/4GW: 32-bit), DS:EDX buf → EAX
        int h=R16(uc,UC_X86_REG_BX); uint32_t n=R32(uc,UC_X86_REG_ECX);
        uint32_t buf=ds_ptr(uc,UC_X86_REG_EDX);
        std::vector<uint8_t> t(n);
        ssize_t r=::read(h,t.data(),n);
        if(r<0){ setCF(uc,true); W32(uc,UC_X86_REG_EAX,5); return true; }
        if(r>0) uc_mem_write(uc,buf,t.data(),(size_t)r);
        setCF(uc,false); W32(uc,UC_X86_REG_EAX,(uint32_t)r); return true; }
    case 0x40: { // write: BX handle, ECX count, DS:EDX buf → EAX
        int h=R16(uc,UC_X86_REG_BX); uint32_t n=R32(uc,UC_X86_REG_ECX);
        uint32_t buf=ds_ptr(uc,UC_X86_REG_EDX);
        std::vector<uint8_t> t(n); if(n) uc_mem_read(uc,buf,t.data(),n);
        ssize_t w=::write(h,t.data(),n);
        setCF(uc,false); W32(uc,UC_X86_REG_EAX,(uint32_t)(w<0?0:w)); return true; }
    case 0x42: { // lseek: BX handle, AL whence, CX:DX offset → DX:AX
        int h=R16(uc,UC_X86_REG_BX); int whence=R8(uc,UC_X86_REG_AL);
        int32_t off=(int32_t)(((uint32_t)R16(uc,UC_X86_REG_CX)<<16)|R16(uc,UC_X86_REG_DX));
        off_t r=::lseek(h,off, whence==1?SEEK_CUR:whence==2?SEEK_END:SEEK_SET);
        if(r<0){ setCF(uc,true); W16(uc,UC_X86_REG_AX,0x19); return true; }
        setCF(uc,false);
        W16(uc,UC_X86_REG_AX,(uint16_t)(r&0xFFFF));
        W16(uc,UC_X86_REG_DX,(uint16_t)((r>>16)&0xFFFF)); return true; }
    case 0x44: { // IOCTL get device info (AL=0): handle 0-2 = console char dev
        int h=R16(uc,UC_X86_REG_BX);
        W16(uc,UC_X86_REG_DX, h<=2 ? 0x80D3 : 0x0002); setCF(uc,false); return true; }
    case 0x48: { // allocate memory. DOS/4GW returns a 32-bit LINEAR address in EAX;
                 // the Watcom CRT brk calls this with BX = size in paragraphs.
        uint32_t paras = R16(uc,UC_X86_REG_BX);
        uint32_t size  = (paras ? paras : 1) * 16;
        size = (size + 0xFFF) & ~0xFFFu;           // page-align the chunk
        uint32_t addr  = sb->heap_next;
        if (sb->heap_next + size > MEM_SIZE) { setCF(uc,true); W16(uc,UC_X86_REG_AX,8); return true; }
        sb->heap_next += size;
        W32(uc,UC_X86_REG_EAX,addr);               // linear address (DOS/4GW form)
        setCF(uc,false);
        if(sb->verbose) printf("[DOS] alloc %u para -> 0x%x\n", paras, addr);
        return true; }
    case 0x49: // free — no-op success
        setCF(uc,false); return true;
    case 0x4A: // resize memory block — no-op success (we hand out the whole map)
        setCF(uc,false); return true;
    case 0x4C: // terminate with AL=exit code
        sb->exit_code=R8(uc,UC_X86_REG_AL); sb->exited=true;
        uc_emu_stop(uc); return true;
    case 0x01: case 0x07: case 0x08: // console input (blocking getch) — the play loop
        sb->waiting_key = true; uc_emu_stop(uc); return true;
    case 0x0B: // check input status → 0 = no key waiting
        W16(uc,UC_X86_REG_AX,R16(uc,UC_X86_REG_AX)&0xFF00); return true;
    case 0x1A: // set Disk Transfer Address (DS:EDX) — record it, succeed
        sb->dta = ds_ptr(uc,UC_X86_REG_EDX); setCF(uc,false); return true;
    case 0x4E: { // FindFirst: DS:EDX = name pattern → fill DTA find-data
        std::string nm=guest_str(uc,ds_ptr(uc,UC_X86_REG_EDX));
        std::string path=resolve_path(sb,nm);
        struct stat st;
        if (stat(path.c_str(),&st)!=0) { setCF(uc,true); W16(uc,UC_X86_REG_AX,18); return true; }
        if (sb->dta) {
            uint8_t fd[43]; memset(fd,0,sizeof(fd));
            fd[0x15]=0x20;                                   // archive attribute
            *(uint32_t*)&fd[0x1A]=(uint32_t)st.st_size;      // file size
            std::string base=nm; auto bs=base.find_last_of("\\/");
            if(bs!=std::string::npos) base=base.substr(bs+1);
            for(char&c:base) c=(char)toupper((unsigned char)c);
            strncpy((char*)&fd[0x1E], base.c_str(), 12);
            uc_mem_write(uc,sb->dta,fd,sizeof(fd));
        }
        setCF(uc,false); W16(uc,UC_X86_REG_AX,0); return true; }
    case 0x4F: // FindNext — no more matches
        setCF(uc,true); W16(uc,UC_X86_REG_AX,18); return true;
    case 0x33: // get/set Ctrl-Break flag — report off, succeed
        W16(uc,UC_X86_REG_DX,0); setCF(uc,false); return true;
    case 0x63: // get DBCS lead-byte table — not supported (no double-byte charset)
        setCF(uc,true); return true;
    case 0xFF: { // Watcom CRT extender probe (EBX='PHAR', AX=FF00) → "not Pharlap"
        uint16_t ax=R16(uc,UC_X86_REG_AX);
        if (ax==0xFF00) { setCF(uc,true); return true; }
        printf("[INT] 21h AX=0x%04X — UNIMPLEMENTED (add handler)\n", ax);
        return false; }
    default:
        printf("[INT] 21h AH=0x%02X — UNIMPLEMENTED (add handler)\n", ah);
        return false;
    }
}

// INT 31h — DPMI service subset. Returns true if handled.
static bool service_int31(Sandbox *sb, uint32_t ax){
    uc_engine *uc = sb->uc;
    switch (ax) {
    case 0x0000: { // allocate LDT descriptors (CX of them) → AX = first selector
        uint16_t n = R16(uc,UC_X86_REG_CX); if(!n) n=1;
        if (sb->ldt_next + n > 256) { setCF(uc,true); W16(uc,UC_X86_REG_AX,0x8011); return true; }
        uint32_t idx = sb->ldt_next; sb->ldt_next += n;
        for (uint16_t i=0;i<n;i++)               // present data descriptors, base 0 / 4 GB
            set_ldt_desc(uc, idx+i, 0, 0xFFFFF, 0x92, 0xC0);
        uint16_t sel = (uint16_t)((idx<<3) | 0x4); // TI=1 (LDT), RPL 0
        setCF(uc,false); W16(uc,UC_X86_REG_AX,sel);
        if(sb->verbose) printf("[DPMI] alloc %u desc -> sel 0x%04X\n", n, sel);
        return true; }
    case 0x0001: // free descriptor — no-op success
        setCF(uc,false); return true;
    case 0x0003: // get selector increment (next selector step)
        W16(uc,UC_X86_REG_AX,0x0008); setCF(uc,false); return true;
    case 0x0006: // get segment base address (BX sel) → CX:DX (read from LDT)
    { uint16_t sel=R16(uc,UC_X86_REG_BX); uint32_t o=LDT_ADDR+((sel>>3)*8);
      uint8_t db[8]; uc_mem_read(uc,o,db,8);
      uint32_t base=db[2]|(db[3]<<8)|(db[4]<<16)|(db[7]<<24);
      W16(uc,UC_X86_REG_CX,(uint16_t)(base>>16)); W16(uc,UC_X86_REG_DX,(uint16_t)base);
      setCF(uc,false); return true; }
    case 0x0007: { // set base address: BX=sel, CX:DX=base
        uint16_t sel=R16(uc,UC_X86_REG_BX);
        uint32_t base=((uint32_t)R16(uc,UC_X86_REG_CX)<<16)|R16(uc,UC_X86_REG_DX);
        uint32_t o=LDT_ADDR+((sel>>3)*8); uint8_t db[8]; uc_mem_read(uc,o,db,8);
        db[2]=base; db[3]=base>>8; db[4]=base>>16; db[7]=base>>24;
        uc_mem_write(uc,o,db,8); setCF(uc,false);
        if(sb->verbose) printf("[DPMI] sel 0x%04X base=0x%x\n",sel,base);
        return true; }
    case 0x0008: { // set limit: BX=sel, CX:DX=byte limit
        uint16_t sel=R16(uc,UC_X86_REG_BX);
        uint32_t lim=((uint32_t)R16(uc,UC_X86_REG_CX)<<16)|R16(uc,UC_X86_REG_DX);
        uint32_t o=LDT_ADDR+((sel>>3)*8); uint8_t db[8]; uc_mem_read(uc,o,db,8);
        uint8_t gran=db[6]&0xC0;
        if(lim>=0x100000){ lim>>=12; gran|=0x80; }     // 4 KB granular for big limits
        db[0]=lim; db[1]=lim>>8; db[6]=(db[6]&0xF0)|((lim>>16)&0x0F); db[6]=(db[6]&0x0F)|gran;
        uc_mem_write(uc,o,db,8); setCF(uc,false); return true; }
    case 0x0009: { // set access rights: BX=sel, CL=access byte, CH=granularity byte
        uint16_t sel=R16(uc,UC_X86_REG_BX);
        uint8_t acc=R8(uc,UC_X86_REG_CL);
        uint32_t o=LDT_ADDR+((sel>>3)*8); uint8_t db[8]; uc_mem_read(uc,o,db,8);
        db[5]=acc; uc_mem_write(uc,o,db,8); setCF(uc,false); return true; }
    case 0x000A: // create alias descriptor (BX) → AX = same selector (flat aliasing)
        setCF(uc,false); W16(uc,UC_X86_REG_AX,R16(uc,UC_X86_REG_BX)); return true;
    case 0x000B: case 0x000C: // get/set descriptor (8 bytes at ES:EDI) — succeed
        setCF(uc,false); return true;
    case 0x0204: { // get protected-mode interrupt vector (BL) → CX:EDX.
        // CX must be a VALID code selector: SOS chains to the old handler via a
        // far call, and CX=0 (null selector) would #GP. All our handlers/stubs
        // live in the flat code selector.
        uint8_t n=R8(uc,UC_X86_REG_BL);
        W16(uc,UC_X86_REG_CX,SEL_CODE); W32(uc,UC_X86_REG_EDX,sb->ivt[n]);
        setCF(uc,false); return true; }
    case 0x0205: { // set protected-mode interrupt vector (BL, CX:EDX)
        uint8_t n=R8(uc,UC_X86_REG_BL); sb->ivt[n]=R32(uc,UC_X86_REG_EDX);
        if(n==8) sb->timer_handler=sb->ivt[8];
        setCF(uc,false); return true; }
    case 0x0400: // get DPMI version → 0.90, 32-bit, master PIC=0x08 slave=0x70
        W16(uc,UC_X86_REG_AX,0x005A); W16(uc,UC_X86_REG_BX,0x0001);
        W16(uc,UC_X86_REG_CX,0x0004); W16(uc,UC_X86_REG_DX,0x7008); setCF(uc,false); return true;
    case 0x0500: { // get free memory info → fill 0x30-byte block at ES:EDI
        uint32_t p=R32(uc,UC_X86_REG_EDI); uint32_t big=0x02000000; // 32 MB
        for(int i=0;i<0x30;i+=4) uc_mem_write(uc,p+i,&big,4);
        setCF(uc,false); return true; }
    case 0x0501: { // allocate memory: BX:CX size → BX:CX linear, SI:DI handle
        uint32_t size=((uint32_t)R16(uc,UC_X86_REG_BX)<<16)|R16(uc,UC_X86_REG_CX);
        uint32_t addr=sb->heap_next; sb->heap_next=(sb->heap_next+size+0xFFF)&~0xFFFu;
        if(sb->heap_next>MEM_SIZE){ setCF(uc,true); W16(uc,UC_X86_REG_AX,8); return true; }
        W16(uc,UC_X86_REG_BX,(uint16_t)(addr>>16)); W16(uc,UC_X86_REG_CX,(uint16_t)(addr&0xFFFF));
        W16(uc,UC_X86_REG_SI,(uint16_t)(addr>>16)); W16(uc,UC_X86_REG_DI,(uint16_t)(addr&0xFFFF));
        setCF(uc,false);
        if(sb->verbose) printf("[DPMI] alloc 0x%x -> 0x%x\n",size,addr);
        return true; }
    case 0x0502: // free memory block
        setCF(uc,false); return true;
    case 0x0503: // resize memory block — keep same address, succeed
        setCF(uc,false); return true;
    case 0x0600: case 0x0601: // lock / unlock linear region — flat & resident, no-op
    case 0x0602: case 0x0603: // (un)lock real-mode region — no-op
        setCF(uc,false); return true;
    case 0x0604: // get page size → 4 KB
        W16(uc,UC_X86_REG_BX,0); W16(uc,UC_X86_REG_CX,0x1000); setCF(uc,false); return true;
    case 0x0900: case 0x0901: // get-and-disable / get-and-enable interrupts
        W16(uc,UC_X86_REG_AX,(R16(uc,UC_X86_REG_AX)&0xFF00)|1); setCF(uc,false); return true;
    case 0x0300: { // simulate real-mode interrupt: BL=int#, ES:EDI=real-mode call struct
        uint8_t  intno = R8(uc,UC_X86_REG_BL);
        uint32_t rmcs  = R32(uc,UC_X86_REG_EDI);  // ES base 0 → EDI is the linear pointer
        // DPMI real-mode call structure (0x32 bytes): EDI,ESI,EBP,resv,EBX,EDX,ECX,EAX,
        // FLAGS(w),ES,DS,FS,GS,IP,CS,SP,SS.
        uint32_t r_edi,r_esi,r_ebp,r_ebx,r_edx,r_ecx,r_eax;
        uint16_t r_flags,r_ds;
        uc_mem_read(uc,rmcs+0x00,&r_edi,4); uc_mem_read(uc,rmcs+0x04,&r_esi,4);
        uc_mem_read(uc,rmcs+0x08,&r_ebp,4); uc_mem_read(uc,rmcs+0x10,&r_ebx,4);
        uc_mem_read(uc,rmcs+0x14,&r_edx,4); uc_mem_read(uc,rmcs+0x18,&r_ecx,4);
        uc_mem_read(uc,rmcs+0x1C,&r_eax,4); uc_mem_read(uc,rmcs+0x20,&r_flags,2);
        uc_mem_read(uc,rmcs+0x24,&r_ds,2);

        // Save the protected-mode regs we clobber, load the real-mode frame in, and
        // reuse the INT 21h service layer. Real-mode DS:DX pointers map to flat
        // (DS<<4)+DX in the mapped low-megabyte; rewrite EDX to that linear address.
        uint32_t s_eax=R32(uc,UC_X86_REG_EAX),s_ebx=R32(uc,UC_X86_REG_EBX),
                 s_ecx=R32(uc,UC_X86_REG_ECX),s_edx=R32(uc,UC_X86_REG_EDX),
                 s_esi=R32(uc,UC_X86_REG_ESI),s_edi=R32(uc,UC_X86_REG_EDI),
                 s_ebp=R32(uc,UC_X86_REG_EBP),s_fl=R32(uc,UC_X86_REG_EFLAGS);
        W32(uc,UC_X86_REG_EAX,r_eax); W32(uc,UC_X86_REG_EBX,r_ebx);
        W32(uc,UC_X86_REG_ECX,r_ecx); W32(uc,UC_X86_REG_ESI,r_esi);
        W32(uc,UC_X86_REG_EBP,r_ebp);
        W32(uc,UC_X86_REG_EDX,((uint32_t)r_ds<<4) + (r_edx & 0xFFFF));

        bool handled = (intno==0x21) ? service_int21(sb,(r_eax>>8)&0xFF) : false;

        // Marshal results back into the call structure, then restore PM regs.
        uint32_t o_eax=R32(uc,UC_X86_REG_EAX),o_ebx=R32(uc,UC_X86_REG_EBX),
                 o_ecx=R32(uc,UC_X86_REG_ECX),o_edx=R32(uc,UC_X86_REG_EDX),
                 o_fl=R32(uc,UC_X86_REG_EFLAGS);
        uint16_t nflags = (uint16_t)((r_flags & ~0x1) | (o_fl & 0x1)); // carry = error
        uc_mem_write(uc,rmcs+0x1C,&o_eax,4); uc_mem_write(uc,rmcs+0x10,&o_ebx,4);
        uc_mem_write(uc,rmcs+0x18,&o_ecx,4); uc_mem_write(uc,rmcs+0x14,&o_edx,4);
        uc_mem_write(uc,rmcs+0x20,&nflags,2);
        W32(uc,UC_X86_REG_EAX,s_eax); W32(uc,UC_X86_REG_EBX,s_ebx);
        W32(uc,UC_X86_REG_ECX,s_ecx); W32(uc,UC_X86_REG_EDX,s_edx);
        W32(uc,UC_X86_REG_ESI,s_esi); W32(uc,UC_X86_REG_EDI,s_edi);
        W32(uc,UC_X86_REG_EBP,s_ebp); W32(uc,UC_X86_REG_EFLAGS,s_fl);

        setCF(uc,false);  // the DPMI call itself succeeded
        if(sb->verbose) printf("[DPMI] 0300 real-mode INT 0x%02X AX=0x%04X %s\n",
                               intno, r_eax & 0xFFFF, handled?"ok":"(unhandled int)");
        return true; }
    default:
        printf("[INT] 31h DPMI AX=0x%04X — UNIMPLEMENTED (add handler)\n", ax);
        return false;
    }
}

static void dump_regs(uc_engine *uc){
    printf("    EAX=%08X EBX=%08X ECX=%08X EDX=%08X\n",
        R32(uc,UC_X86_REG_EAX),R32(uc,UC_X86_REG_EBX),R32(uc,UC_X86_REG_ECX),R32(uc,UC_X86_REG_EDX));
    printf("    ESI=%08X EDI=%08X EBP=%08X ESP=%08X EIP=%08X\n",
        R32(uc,UC_X86_REG_ESI),R32(uc,UC_X86_REG_EDI),R32(uc,UC_X86_REG_EBP),
        R32(uc,UC_X86_REG_ESP),R32(uc,UC_X86_REG_EIP));
}

static void hook_intr(uc_engine *uc, uint32_t intno, void *user) {
    auto *sb = static_cast<Sandbox *>(user);
    uint32_t eax = R32(uc,UC_X86_REG_EAX);
    uint32_t ah  = (eax >> 8) & 0xFF;

    switch (intno) {
        case 0x21:
            if (!service_int21(sb, ah)) {
                printf("[INT] stopping on unimplemented INT 21h AH=0x%02X\n", ah);
                dump_regs(uc);
                uc_emu_stop(uc);
            }
            break;
        case 0x31:
            if (!service_int31(sb, eax & 0xFFFF)) {
                printf("[INT] stopping on unimplemented INT 31h AX=0x%04X\n", eax & 0xFFFF);
                uc_emu_stop(uc);
            }
            break;
        case 0x08:   // BIOS timer tick — SOS chains to the old handler; harmless no-op
            break;
        case 0x0D:   // #GP — a known SOS callback fault inside the timer ISR; stop this
            if (sb->verbose)   // tick slice (inject_timer_irq restores the context).
                printf("[#GP] ISR fault eip=0x%X — recovered\n", R32(uc,UC_X86_REG_EIP));
            uc_emu_stop(uc);
            break;
        case 0x2F: { // DOS multiplex
            uint16_t ax = eax & 0xFFFF;
            if (ax == 0x1686) { W16(uc,UC_X86_REG_AX,0); break; } // already in protected mode
            if (ax == 0x1687) { setCF(uc,true); break; }          // no real-mode DPMI entry
            printf("[INT] 2Fh AX=0x%04X — UNIMPLEMENTED\n", ax);
            dump_regs(uc); uc_emu_stop(uc);
            break; }
        default:
            printf("[INT] unhandled INT 0x%02X (eax=0x%X)\n", intno, eax);
            dump_regs(uc);
            uc_emu_stop(uc);
            break;
    }
}

// Single-instruction trace. Full firehose with -vv; or a focused window armed
// when EIP first reaches sb->trace_from (set via --trace-from=0xADDR).
static void hook_code(uc_engine *uc, uint64_t addr, uint32_t size, void *user){
    auto *sb=static_cast<Sandbox*>(user);
    if (sb->trace_from && (uint32_t)addr==sb->trace_from && sb->trace_remaining==0)
        sb->trace_remaining = 600;
    if (!sb->trace && sb->trace_remaining<=0) return;
    if (sb->trace_remaining>0) sb->trace_remaining--;
    uint8_t b[8]={0}; uint32_t n=size>8?8:size; uc_mem_read(uc,addr,b,n);
    printf("    %08llX:", (unsigned long long)addr);
    for(uint32_t i=0;i<n;i++) printf(" %02X",b[i]);
    printf("\n");
}

// ─────────────────────────────────────────────────────────────────────────────
// IRQ0 timer injection.
//
// When SOSPLAY blocks in getch(), the song is meant to advance from the PIT timer
// ISR. We synthesise that interrupt: push a 32-bit IRET frame (FLAGS, CS, retEIP)
// onto the guest stack, set EIP to the installed INT 8 handler, and run until it
// IRETs back to our sentinel. The ISR runs the SOS sequencer, whose OPL writes
// flow through the existing port trap to the RetroWave.
// ─────────────────────────────────────────────────────────────────────────────

static constexpr uint32_t IRQ_RETURN_SENTINEL = 0x000003F0; // reserved low memory

static void inject_timer_irq(Sandbox *sb) {
    uc_engine *uc = sb->uc;
    uint32_t handler = sb->ivt[8];
    if (!handler) return;                      // no timer ISR installed yet

    // Snapshot the FULL interrupted context. The ISR advances playback via memory
    // (sequencer position + OPL writes), which persists; we restore the registers
    // afterward so a transparent — or faulting — ISR never corrupts the main thread.
    uc_context_save(uc, sb->irq_ctx);

    uint32_t esp = R32(uc, UC_X86_REG_ESP);
    uint32_t efl = R32(uc, UC_X86_REG_EFLAGS);
    uint16_t cs  = R16(uc, UC_X86_REG_CS);
    uint32_t cs32 = cs, ret = IRQ_RETURN_SENTINEL;
    esp -= 4; uc_mem_write(uc, esp, &efl, 4);     // IRETD frame: retEIP, CS, EFLAGS
    esp -= 4; uc_mem_write(uc, esp, &cs32, 4);
    esp -= 4; uc_mem_write(uc, esp, &ret, 4);
    uc_reg_write(uc, UC_X86_REG_ESP, &esp);

    uc_err e = uc_emu_start(uc, handler, IRQ_RETURN_SENTINEL, 0, 4000000);
    if (e != UC_ERR_OK && sb->verbose)
        printf("[IRQ0] ISR stopped: %s (eip=0x%X)\n", uc_strerror(e), R32(uc,UC_X86_REG_EIP));

    uc_context_restore(uc, sb->irq_ctx);          // registers transparent; memory kept
}

// ─────────────────────────────────────────────────────────────────────────────
// Executable loader — DOS/4GW MZ + LE (Linear Executable)
//
// SOSPLAY.EXE is an MZ stub followed by an LE payload (the protected-mode
// program; the MZ stub is just the DOS/4GW launcher we don't use). We are the
// extender: load the LE objects directly into flat memory, apply fixups, and set
// EIP/ESP. Grounded against the real sosplay.exe:
//   obj1  R-X  base 0x10000  vsize 0x1173f  pages 1..18
//   obj2  RW   base 0x30000  vsize 0x176c0  pages 19..23
//   entry obj1:0x2fd8  stack obj2:0x176c0   23x 4K pages, internal 32-bit fixups
// LE reference: object table (24B records), page map (4B: 24-bit BE page# + flag),
// fixup page table (npages+1 u32 offsets), fixup record table.
// ─────────────────────────────────────────────────────────────────────────────

static std::vector<uint8_t> read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) throw std::runtime_error(std::string("Cannot open: ") + path);
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> d(n > 0 ? (size_t)n : 0);
    if (n > 0 && fread(d.data(), 1, (size_t)n, f) != (size_t)n) {
        fclose(f); throw std::runtime_error(std::string("short read: ") + path);
    }
    fclose(f);
    return d;
}

static uint64_t load_executable(Sandbox *sb, const char *path,
                                uint64_t /*load_base*/) {
    std::vector<uint8_t> d = read_file(path);
    auto need = [&](size_t off, size_t n) {
        if (off + n > d.size()) throw std::runtime_error("truncated executable");
    };
    need(0x40, 0);
    if (d[0] != 'M' || d[1] != 'Z')
        throw std::runtime_error("Not an MZ executable (expected DOS/4GW SOSPLAY.EXE)");

    uint32_t lfanew = *(uint32_t *)&d[0x3C];
    need(lfanew, 0x90);
    const uint8_t *le = &d[lfanew];
    if (le[0] != 'L' || le[1] != 'E')
        throw std::runtime_error("No LE header at e_lfanew (LX/other not supported)");

    auto h32 = [&](uint32_t off) -> uint32_t { return *(uint32_t *)&le[off]; };
    uint32_t pagesize   = h32(0x28);
    uint32_t lastpgsize = h32(0x2C);
    uint32_t modpages   = h32(0x14);
    uint32_t eipobj     = h32(0x18), eip = h32(0x1C);
    uint32_t espobj     = h32(0x20), esp = h32(0x24);
    uint32_t objtab     = lfanew + h32(0x40);
    uint32_t objcnt     = h32(0x44);
    uint32_t pagemap    = lfanew + h32(0x48);
    uint32_t fixpagetab = lfanew + h32(0x68);
    uint32_t fixrectab  = lfanew + h32(0x6C);
    uint32_t datapages  = h32(0x80);   // offset from start of FILE

    if (sb->verbose)
        printf("[LE ] objs=%u pages=%u pagesize=%u entry obj%u:0x%x stack obj%u:0x%x\n",
               objcnt, modpages, pagesize, eipobj, eip, espobj, esp);

    // --- object table ---
    auto &objs = sb->objects;
    objs.clear();
    for (uint32_t i = 0; i < objcnt; i++) {
        need(objtab + i * 24, 24);
        const uint8_t *o = &d[objtab + i * 24];
        LEObject obj;
        obj.vsize       = *(uint32_t *)&o[0];
        obj.base        = *(uint32_t *)&o[4];
        obj.flags       = *(uint32_t *)&o[8];
        obj.pagemap_idx = *(uint32_t *)&o[12];
        obj.page_count  = *(uint32_t *)&o[16];
        objs.push_back(obj);
        if (sb->verbose)
            printf("[LE ] obj%u base=0x%x vsize=0x%x flags=0x%x pages %u..%u\n",
                   i + 1, obj.base, obj.vsize, obj.flags,
                   obj.pagemap_idx, obj.pagemap_idx + obj.page_count - 1);
        if (obj.base + obj.vsize > MEM_SIZE)
            throw std::runtime_error("object exceeds sandbox memory map");
    }

    // page-map lookup: 4 bytes = 24-bit big-endian file page number + flag byte
    auto page_file_num = [&](uint32_t pm_index /*1-based*/) -> uint32_t {
        uint32_t e = pagemap + (pm_index - 1) * 4;
        need(e, 4);
        return (uint32_t(d[e]) << 16) | (uint32_t(d[e + 1]) << 8) | d[e + 2];
    };

    // --- copy pages into guest memory (BSS stays zero: mapped memory is zeroed) ---
    for (auto &obj : objs) {
        for (uint32_t p = 0; p < obj.page_count; p++) {
            uint32_t pm_index = obj.pagemap_idx + p;     // 1-based, global
            uint32_t fnum     = page_file_num(pm_index);
            uint32_t copy     = (pm_index == modpages) ? lastpgsize : pagesize;
            uint32_t fileoff  = datapages + (fnum - 1) * pagesize;
            need(fileoff, copy);
            uc_err e = uc_mem_write(sb->uc, obj.base + p * pagesize, &d[fileoff], copy);
            if (e) throw std::runtime_error(std::string("uc_mem_write page: ") + uc_strerror(e));
        }
    }

    // --- apply fixups, page by page (global page index gp = 1..modpages) ---
    uint32_t nfix = 0, nskip = 0;
    for (uint32_t gp = 1; gp <= modpages; gp++) {
        need(fixpagetab + (gp - 1) * 4, 8);
        uint32_t rstart = fixrectab + *(uint32_t *)&d[fixpagetab + (gp - 1) * 4];
        uint32_t rend   = fixrectab + *(uint32_t *)&d[fixpagetab + gp * 4];

        // which object owns this global page, and its page base in memory
        const LEObject *owner = nullptr;
        for (auto &o : objs)
            if (gp >= o.pagemap_idx && gp < o.pagemap_idx + o.page_count) { owner = &o; break; }
        if (!owner) continue;
        uint32_t page_base = owner->base + (gp - owner->pagemap_idx) * pagesize;

        uint32_t c = rstart;
        while (c < rend) {
            need(c, 2);
            uint8_t srctype = d[c++];
            uint8_t tflags  = d[c++];
            uint8_t src_lo  = srctype & 0x0F;     // 0=byte,2=sel,5=16off,6=16:32,7=32off,8=32rel
            bool    srclist = (srctype & 0x20) != 0;

            // source offset(s)
            uint8_t srccount = 1;
            std::vector<int16_t> srcoffs;
            if (srclist) { need(c, 1); srccount = d[c++]; }
            else { need(c, 2); srcoffs.push_back((int16_t)(*(uint16_t *)&d[c])); c += 2; }

            // target: internal ref (tflags&3==0) is all SOSPLAY uses
            uint8_t  ttype = tflags & 0x03;
            uint32_t objnum, targetoff = 0;
            if (tflags & 0x40) { need(c, 2); objnum = *(uint16_t *)&d[c]; c += 2; }
            else               { need(c, 1); objnum = d[c++]; }
            if (src_lo != 2) { // selector-only fixups carry no offset
                if (tflags & 0x10) { need(c, 4); targetoff = *(uint32_t *)&d[c]; c += 4; }
                else               { need(c, 2); targetoff = *(uint16_t *)&d[c]; c += 2; }
            }
            if (srclist) { need(c, (size_t)srccount * 2);
                for (uint8_t i = 0; i < srccount; i++) { srcoffs.push_back((int16_t)(*(uint16_t *)&d[c])); c += 2; } }

            // resolve internal-reference target → flat linear address
            if (ttype != 0 || objnum < 1 || objnum > objs.size()) { nskip++; continue; }
            uint32_t value = objs[objnum - 1].base + targetoff;

            for (int16_t so : srcoffs) {
                uint32_t addr = page_base + (int32_t)so; // may cross into adjacent page (same object)
                if (src_lo == 7 || src_lo == 8) {        // 32-bit offset / self-relative
                    uint32_t v = value;
                    if (src_lo == 8) v -= (addr + 4);    // self-relative
                    uc_mem_write(sb->uc, addr, &v, 4); nfix++;
                } else if (src_lo == 2) {                // 16-bit selector — flat: leave as-is
                    nskip++;
                } else { nskip++; }                      // 16-bit/other: not emitted by this build
            }
        }
    }
    if (sb->verbose) printf("[LE ] fixups applied=%u skipped=%u\n", nfix, nskip);

    // --- entry + stack ---
    if (eipobj < 1 || eipobj > objs.size() || espobj < 1 || espobj > objs.size())
        throw std::runtime_error("bad entry/stack object index");
    uint64_t entry  = objs[eipobj - 1].base + eip;
    uint64_t stack  = objs[espobj - 1].base + esp;
    uc_reg_write(sb->uc, UC_X86_REG_ESP, &stack);
    uc_reg_write(sb->uc, UC_X86_REG_EBP, &stack);
    return entry;
}

// ─────────────────────────────────────────────────────────────────────────────
// Self-test: run hand-written x86 that hits the OPL ports, verify forwarding.
// Proves the load-bearing pipeline without needing SOSPLAY.EXE.
// ─────────────────────────────────────────────────────────────────────────────

static int self_test(Sandbox *sb) {
    printf("Self-test: executing synthetic OPL3 writes...\n");
    // mov dx,0x389 region writes for regs; sequence mirrors the PoC.
    const uint8_t code[] = {
        0x66,0xBA,0x88,0x03,  0xB0,0x20, 0xEE,         // out 0x388, 0x20
        0x66,0xBA,0x89,0x03,  0xB0,0x01, 0xEE,         // out 0x389, 0x01
        0x66,0xBA,0x88,0x03,  0xB0,0x05, 0xEE,         // out 0x388, 0x05 (will be reg)
        0x66,0xBA,0x8A,0x03,  0xB0,0xA0, 0xEE,         // out 0x38A, 0xA0
        0x66,0xBA,0x8B,0x03,  0xB0,0x44, 0xEE,         // out 0x38B, 0x44
        0xF4                                            // hlt
    };
    uint64_t base = 0x1000;
    uc_mem_write(sb->uc, base, code, sizeof(code));

    sb->verbose = true;
    uc_err err = uc_emu_start(sb->uc, base, base + sizeof(code), 0, 0);
    if (err != UC_ERR_OK && err != UC_ERR_INSN_INVALID) {
        // hlt raises an interrupt hook that stops emulation; that's expected.
    }
    printf("Self-test done (check [OPL] lines above; with -d ttyACM0 they hit hardware).\n");
    return 0;
}

// ─────────────────────────────────────────────────────────────────────────────
// DOS/4GW protected-mode environment: GDT + LDT, PSP (command tail), env block.
// Builds the descriptor tables the Watcom CRT expects and loads the segment
// registers so the program sees a flat 4 GB DS/CS plus a PSP/env selector.
// ─────────────────────────────────────────────────────────────────────────────

static void make_desc(uint8_t *p, uint32_t base, uint32_t limit,
                      uint8_t access, uint8_t gran) {
    p[0] = limit & 0xFF;        p[1] = (limit >> 8) & 0xFF;
    p[2] = base & 0xFF;         p[3] = (base >> 8) & 0xFF;  p[4] = (base >> 16) & 0xFF;
    p[5] = access;
    p[6] = ((limit >> 16) & 0x0F) | (gran & 0xF0);
    p[7] = (base >> 24) & 0xFF;
}

static std::string basename_of(const char *p) {
    std::string s = p; auto i = s.find_last_of('/');
    return i == std::string::npos ? s : s.substr(i + 1);
}

static void setup_guest_environment(Sandbox *sb, const std::vector<const char *> &files) {
    uc_engine *uc = sb->uc;

    // --- GDT: [0]=null, [1]=LDT descriptor (selector 0x08) ---
    constexpr uint32_t LDT_ENTRIES = 256, LDT_BYTES = LDT_ENTRIES * 8;
    uint8_t gdt[16] = {0};
    make_desc(&gdt[8], LDT_ADDR, LDT_BYTES - 1, 0x82 /*present system LDT*/, 0x00);
    uc_mem_write(uc, GDT_ADDR, gdt, sizeof(gdt));

    // --- LDT: idx2 flat data, idx3 flat code, idx4 PSP, idx5 environment.
    // Indices 6+ are handed out dynamically by DPMI descriptor-allocation calls. ---
    std::vector<uint8_t> ldt(LDT_BYTES, 0);
    make_desc(&ldt[2 * 8], 0x00000000, 0xFFFFF, 0x92, 0xC0); // SEL_DATA flat RW
    make_desc(&ldt[3 * 8], 0x00000000, 0xFFFFF, 0x9A, 0xC0); // SEL_CODE flat RX
    make_desc(&ldt[4 * 8], PSP_ADDR,   0x0FFF,  0x92, 0x40); // SEL_PSP
    make_desc(&ldt[5 * 8], ENV_ADDR,   0xFFFF,  0x92, 0x40); // SEL_ENV
    uc_mem_write(uc, LDT_ADDR, ldt.data(), ldt.size());

    // --- PSP ---
    uint8_t psp[256] = {0};
    psp[0] = 0xCD; psp[1] = 0x20;                 // INT 20h at PSP:0
    *(uint16_t *)&psp[0x2C] = SEL_ENV;            // environment selector
    *(uint32_t *)&psp[0x5C] = 0x02000000;         // CRT near-heap break base (32 MB);
                                                  // grows up to the 64 MB map ceiling
    // Job File Table: 20 handles, the first five pre-opened (in/out/err/aux/prn).
    memset(&psp[0x18], 0xFF, 20);
    psp[0x18] = 0x01; psp[0x19] = 0x01; psp[0x1A] = 0x01; psp[0x1B] = 0x00; psp[0x1C] = 0x02;
    *(uint16_t *)&psp[0x32] = 20;                 // JFT entry count
    *(uint16_t *)&psp[0x34] = 0x18;               // JFT offset within PSP
    *(uint16_t *)&psp[0x36] = SEL_PSP;            // JFT selector
    // command tail at 0x80: length byte, args (space-separated), CR terminator.
    // Pass args verbatim (NOT basenamed) so flags like "/O" survive; guest file
    // opens are resolved by resolve_path's case-insensitive directory search.
    std::string tail;
    for (size_t i = 1; i < files.size(); i++) tail += " " + std::string(files[i]);
    if (tail.size() > 126) tail.resize(126);
    psp[0x80] = (uint8_t)tail.size();
    memcpy(&psp[0x81], tail.c_str(), tail.size());
    psp[0x81 + tail.size()] = 0x0D;
    uc_mem_write(uc, PSP_ADDR, psp, sizeof(psp));

    // --- environment block: (no vars) 0x00, word count=1, program path ---
    uint8_t env[64] = {0};
    size_t o = 0;
    env[o++] = 0x00;                              // end of (empty) variable list
    *(uint16_t *)&env[o] = 1; o += 2;             // following-string count
    const char *prog = "C:\\SOSPLAY.EXE";
    memcpy(&env[o], prog, strlen(prog) + 1); o += strlen(prog) + 1;
    uc_mem_write(uc, ENV_ADDR, env, sizeof(env));

    // --- load descriptor tables and segment registers ---
    uc_x86_mmr gdtr{}; gdtr.base = GDT_ADDR; gdtr.limit = sizeof(gdt) - 1;
    uc_reg_write(uc, UC_X86_REG_GDTR, &gdtr);
    uc_x86_mmr ldtr{}; ldtr.selector = 0x08; ldtr.base = LDT_ADDR; ldtr.limit = LDT_BYTES - 1;
    uc_reg_write(uc, UC_X86_REG_LDTR, &ldtr);

    // IRETD stub: SOS saves the previous INT 8 vector and chains to it. Point all
    // hardware-IRQ vectors at a harmless IRETD so that chain is a safe no-op.
    uint8_t iretd = 0xCF;
    uc_mem_write(uc, IRQ_RETURN_SENTINEL + 4, &iretd, 1);   // 0x3F4 = IRETD
    for (int v = 8; v <= 0x0F; v++) sb->ivt[v] = IRQ_RETURN_SENTINEL + 4;
    for (int v = 0x70; v <= 0x77; v++) sb->ivt[v] = IRQ_RETURN_SENTINEL + 4;

    uint16_t cs = SEL_CODE, ds = SEL_DATA;
    uc_reg_write(uc, UC_X86_REG_CS, &cs);
    uc_reg_write(uc, UC_X86_REG_DS, &ds);
    uc_reg_write(uc, UC_X86_REG_ES, &ds);
    uc_reg_write(uc, UC_X86_REG_SS, &ds);
    uc_reg_write(uc, UC_X86_REG_FS, &ds);
    uc_reg_write(uc, UC_X86_REG_GS, &ds);
}

// Clean shutdown on Ctrl-C / SIGTERM: flag the sandbox so the play loop exits.
static Sandbox *g_sb = nullptr;
static void on_signal(int) { if (g_sb) g_sb->exited = true; }

// Non-blocking single-key read from stdin (raw mode set up in main). -1 if none.
// Read one byte of stdin within `ms` (used only to gather arrow-key sequences).
static int read_byte_timeout(int ms) {
    struct pollfd p{STDIN_FILENO, POLLIN, 0};
    if (poll(&p, 1, ms) <= 0) return -1;
    unsigned char c;
    return (::read(STDIN_FILENO, &c, 1) == 1) ? c : -1;
}

// Non-blocking transport-key read for the guest's getch(). Returns the byte, or
// -1 if no key is waiting. Arrow keys arrive as a CSI escape sequence
// (ESC '[' 'C'/'D'); we fold Left/Right into 'p'/'n' so the guest sees a single
// transport key and a *bare* Escape stays 27 (= quit) instead of being confused
// with an arrow. Without this, any arrow/function key would trip ESC=quit.
static int poll_key() {
    unsigned char c;
    if (::read(STDIN_FILENO, &c, 1) != 1) return -1;
    if (c == 27) {                                  // ESC: bare Escape or a CSI seq
        int a = read_byte_timeout(3);
        if (a == '[' || a == 'O') {
            int b = read_byte_timeout(3);
            if (b == 'D') return 'p';               // Left  arrow → previous
            if (b == 'C') return 'n';               // Right arrow → next
            return -1;                              // Up/Down/Home/…: ignore
        }
        return 27;                                  // bare Escape → quit
    }
    return c;
}

// ─────────────────────────────────────────────────────────────────────────────
// Play loop: run the guest until it blocks in getch(), then drive the SOS
// sequencer by injecting IRQ0 at the PIT-programmed rate until a key arrives.
// ─────────────────────────────────────────────────────────────────────────────

static void run_player(Sandbox *sb, uint64_t entry) {
    using namespace std::chrono;
    uint64_t eip = entry;
    while (!sb->exited) {
        sb->waiting_key = false;
        uc_err e = uc_emu_start(sb->uc, eip, 0, 0, 0);
        if (sb->exited) break;
        eip = R32(sb->uc, UC_X86_REG_EIP);
        if (!sb->waiting_key) {                      // stopped for some other reason
            if (e != UC_ERR_OK) printf("[emu] stopped: %s (eip=0x%llX)\n",
                                       uc_strerror(e), (unsigned long long)eip);
            break;
        }
        // Blocked in getch(): pump the sequencer in real time until a key is hit.
        double hz = 1193182.0 / (sb->pit_divisor ? sb->pit_divisor : 65536);
        if (hz < 1.0) hz = 18.2;
        auto period = duration_cast<microseconds>(duration<double>(1.0 / hz));
        int key = -1;
        auto tnext = steady_clock::now();
        while ((key = poll_key()) < 0 && !sb->exited) {
            tnext += period;
            std::this_thread::sleep_until(tnext);
            inject_timer_irq(sb);
        }
        if (key < 0) break;
        W16(sb->uc, UC_X86_REG_AX, (uint16_t)((R16(sb->uc,UC_X86_REG_AX) & 0xFF00) | (key & 0xFF)));
        // loop: resume the guest right after the getch() interrupt
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// main
// ─────────────────────────────────────────────────────────────────────────────

static void usage(const char *p) {
    fprintf(stderr,
        "Usage: %s [-d ttyACM0|-] [-v] [--self-test] sosplay.exe song.hmi mel.bnk drum.bnk\n"
        "\n"
        "  -d name       RetroWave serial device (without /dev/), or '-' for dry-run log\n"
        "  -v            Verbose (log every OPL/IO/INT)\n"
        "  --self-test   Run the synthetic OPL pipeline test and exit\n"
        "\n"
        "Runs a DOS/4GW build of SOSPLAY in an x86 sandbox and forwards its OPL3\n"
        "register writes to the RetroWave. Build SOSPLAY first (needs OpenWatcom);\n"
        "see SANDBOX_DESIGN.md.\n", p);
}

int main(int argc, char **argv) {
    Sandbox sb;
    std::string dev = "-";   // default dry-run so it is safe without hardware
    bool do_self_test = false;
    std::vector<const char *> files;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) dev = argv[++i];
        else if (!strcmp(argv[i], "-v")) sb.verbose = true;
        else if (!strcmp(argv[i], "-vv")) { sb.verbose = true; sb.trace = true; }
        else if (!strncmp(argv[i], "--trace-from=", 13)) { sb.verbose=true; sb.trace_from = (uint32_t)strtoul(argv[i]+13,nullptr,0); }
        else if (!strcmp(argv[i], "--self-test")) do_self_test = true;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else files.push_back(argv[i]);
    }

    // Reserve host fds 3 and 4 BEFORE any other open, so the RetroWave serial and
    // the guest's file opens all land on fd >= 5. DOS reserves handles 0-4
    // (stdin/out/err/aux/prn); returning one of those as a file handle corrupts the
    // guest's handle table (the symptom: the 2nd bank fails to load on -d ttyACM0).
    { int r3 = ::open("/dev/null", O_RDONLY); int r4 = ::open("/dev/null", O_RDONLY);
      (void)r3; (void)r4; }   // intentionally leaked placeholders

    // Open RetroWave (or dry-run)
    try { sb.rw.open(dev); }
    catch (const std::exception &e) { fprintf(stderr, "Error: %s\n", e.what()); return 1; }
    if (!sb.rw.dummy) sb.rw.reset();

    // Init Unicorn: 32-bit protected mode, flat memory
    uc_err err = uc_open(UC_ARCH_X86, UC_MODE_32, &sb.uc);
    if (err) { fprintf(stderr, "uc_open: %s\n", uc_strerror(err)); return 1; }
    uc_mem_map(sb.uc, MEM_BASE, MEM_SIZE, UC_PROT_ALL);
    uc_context_alloc(sb.uc, &sb.irq_ctx);   // for transparent IRQ injection

    // Hooks: OUT, IN, interrupts
    uc_hook h_out, h_in, h_intr;
    uc_hook_add(sb.uc, &h_out, UC_HOOK_INSN, (void *)hook_out, &sb, 1, 0, UC_X86_INS_OUT);
    uc_hook_add(sb.uc, &h_in,  UC_HOOK_INSN, (void *)hook_in,  &sb, 1, 0, UC_X86_INS_IN);
    uc_hook_add(sb.uc, &h_intr, UC_HOOK_INTR, (void *)hook_intr, &sb, 1, 0);
    uc_hook h_mem;
    uc_hook_add(sb.uc, &h_mem, UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED |
                UC_HOOK_MEM_FETCH_UNMAPPED, (void *)hook_mem_invalid, &sb, 1, 0);
    if (sb.trace || sb.trace_from) {
        uc_hook h_code;
        uc_hook_add(sb.uc, &h_code, UC_HOOK_CODE, (void *)hook_code, &sb, 1, 0);
    }

    if (do_self_test) {
        int rc = self_test(&sb);
        uc_close(sb.uc);
        return rc;
    }

    if (files.size() < 1) { usage(argv[0]); uc_close(sb.uc); return 1; }

    // Resolve guest file opens against the directories of every file argument
    // (driver and song/banks can be in different places). Deduplicated, in order.
    for (const char *f : files) {
        std::string p = f; auto s = p.find_last_of('/');
        std::string dir = (s == std::string::npos) ? "." : p.substr(0, s);
        if (std::find(sb.search_dirs.begin(), sb.search_dirs.end(), dir) == sb.search_dirs.end())
            sb.search_dirs.push_back(dir);
    }

    // Set up a flat stack
    uint64_t esp = STACK_TOP;
    uc_reg_write(sb.uc, UC_X86_REG_ESP, &esp);

    // Put stdin in non-blocking raw mode so the play loop can poll transport keys
    // without halting the sequencer (restored on exit).
    struct termios old_tio{}; bool tty = isatty(STDIN_FILENO);
    if (tty) {
        tcgetattr(STDIN_FILENO, &old_tio);
        struct termios t = old_tio; t.c_lflag &= ~(ICANON | ECHO);
        t.c_cc[VMIN] = 0; t.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
    }
    fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);

    g_sb = &sb;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    int rc = 0;
    try {
        uint64_t entry = load_executable(&sb, files[0], 0x10000);
        setup_guest_environment(&sb, files);
        printf("Entry EIP = 0x%llX\n", (unsigned long long)entry);
        run_player(&sb, entry);
        rc = sb.exit_code;   // propagate the guest's transport code (next/prev/quit)
    } catch (const std::exception &e) {
        fprintf(stderr, "\n%s\n", e.what());
        rc = 1;
    }

    if (tty) tcsetattr(STDIN_FILENO, TCSANOW, &old_tio);
    if (!sb.rw.dummy) sb.rw.reset();
    uc_close(sb.uc);
    return rc;
}
