// Runtime inicial do BO1 (Android ARM64).
// So existe quando o C++ recompilado esta presente (BO1_HAVE_GENERATED).
//
// Historico de correcoes:
//   v08a-v14: (ver relatorios anteriores)
//   v15: bug delete targs no else removido; O_TRUNC->O_APPEND no g_logFd;
//        ExCreateThread loga os primeiros 32 bytes de param para identificar
//        o startAddr_real que o bootstrap espera em r3.
//   v16: ExCreateThread agora cria a thread SUSPENSA (espera NtResumeThread
//        ser chamado). Isso resolve o bug do param zerado: o jogo preenche
//        a estrutura em param DEPOIS de chamar ExCreateThread, e so entao
//        chama NtResumeThread. Usa std::shared_ptr<std::atomic<bool>> para
//        evitar use-after-free entre a thread e NtResumeThread.

#ifdef BO1_HAVE_GENERATED

#include <android/log.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unwind.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ppc_config.h"
#include "ppc_context.h"
#include <image.h>

struct BootStop { std::string reason; };

namespace {

uint8_t* g_base = nullptr;

std::atomic<bool> g_started{false};
std::atomic<bool> g_stop{false};
std::atomic<int>  g_state{0};
std::atomic<bool> g_finished{false};
std::atomic<uint64_t> g_totalCalls{0};
std::atomic<uint64_t> g_lastCallMs{0};

std::mutex g_logMutex;
FILE* g_logFile = nullptr;
int   g_logFd   = -1;

std::mutex g_stateMutex;
std::string g_lastImport;
std::string g_endReason;

constexpr int kLastImportsCap = 32;
std::mutex g_lastImportsMutex;
std::string g_lastImports[kLastImportsCap];
int g_lastImportsHead = 0;
int g_lastImportsCount = 0;

std::mutex g_callsMutex;
std::unordered_map<std::string,uint64_t> g_callCounts;

struct FaultInfo {
    uint64_t fault_addr    = 0;
    uint64_t fault_address = 0;
    uint64_t pc            = 0;
    uint64_t pc_so_offset  = 0;
    char     so_name[256]  = {0};
    char     so_sym[256]   = {0};
    uint64_t r1            = 0;
    uint64_t r2            = 0;
    uint64_t r13           = 0;
    uint64_t lr            = 0;
    uint64_t sp            = 0;
    int      signo         = 0;
    int      si_code       = 0;
    void*    bt[64]        = {0};
    int      bt_size       = 0;
};
thread_local FaultInfo t_fault{};

constexpr uint64_t kArenaSize  = 0x100000000ull;
constexpr uint64_t kTableStart = PPC_IMAGE_BASE + PPC_IMAGE_SIZE;
constexpr uint64_t kTableSize  = PPC_CODE_SIZE * 2;

constexpr uint32_t kHeapStart = 0x40000000u;
constexpr uint32_t kHeapEnd   = 0x80000000u;
constexpr uint32_t kPhysStart = 0xA0000000u;
constexpr uint32_t kPhysEnd   = 0xC8000000u;

constexpr uint64_t kImageGlobalsEnd = 0xA0000000ull;

struct Bump { uint32_t current; uint32_t end; };
std::mutex g_memMutex;
Bump g_heap{kHeapStart, kHeapEnd};
Bump g_phys{kPhysStart, kPhysEnd};

uint32_t g_blr_stub_addr = 0;

// ---- logging ----

void Log(const char* fmt, ...) {
    char text[2048];
    va_list args; va_start(args, fmt); vsnprintf(text, sizeof(text), fmt, args); va_end(args);
    __android_log_print(ANDROID_LOG_INFO, "BO1", "%s", text);
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logFile) { fputs(text, g_logFile); fputc('\n', g_logFile); fflush(g_logFile); }
    if (g_logFd >= 0) fsync(g_logFd);
}

void LogRaw(const char* fmt, ...) {
    char text[2048];
    va_list args; va_start(args, fmt); vsnprintf(text, sizeof(text), fmt, args); va_end(args);
    __android_log_print(ANDROID_LOG_INFO, "BO1", "%s", text);
    if (g_logFd < 0) return;
    size_t n = strnlen(text, sizeof(text) - 1);
    if (n >= sizeof(text)) n = sizeof(text) - 1;
    char line[2100];
    size_t total = (n < sizeof(line) - 2) ? n : sizeof(line) - 2;
    memcpy(line, text, total);
    line[total] = '\n'; line[total+1] = 0;
    ssize_t ignored = write(g_logFd, line, total + 1); (void)ignored;
    fsync(g_logFd);
}

inline void WriteRaw(const char* s, size_t n) {
    if (g_logFd >= 0 && n > 0) {
        ssize_t ignored = write(g_logFd, s, n); (void)ignored;
        // sem fsync aqui: O_SYNC ja garante persistencia sem latencia extra
    }
}

inline void WriteStr(const char* s) {
    if (!s) return; size_t n = 0; while (s[n]) n++; WriteRaw(s, n);
}

inline int U64ToHex(uint64_t v, char* buf) {
    static const char hex[] = "0123456789ABCDEF";
    int n = 0;
    if (v == 0) { buf[0] = '0'; return 1; }
    char tmp[16]; int t = 0;
    while (v > 0 && t < 16) { tmp[t++] = hex[v & 0xF]; v >>= 4; }
    while (t > 0) buf[n++] = tmp[--t];
    return n;
}

inline int IToDec(int v, char* buf) {
    if (v == 0) { buf[0] = '0'; return 1; }
    int n = 0;
    if (v < 0) { buf[n++] = '-'; v = -v; }
    char tmp[12]; int t = 0;
    while (v > 0 && t < 12) { tmp[t++] = '0' + (v % 10); v /= 10; }
    while (t > 0) buf[n++] = tmp[--t];
    return n;
}

inline void WriteHex(const char* prefix, uint64_t v) {
    WriteStr(prefix); char buf[20]; int n = U64ToHex(v, buf); buf[n++] = '\n'; WriteRaw(buf, n);
}

inline void WriteDec(const char* prefix, int v) {
    WriteStr(prefix); char buf[16]; int n = IToDec(v, buf); buf[n++] = '\n'; WriteRaw(buf, n);
}

void PushLastImport(const char* name, PPCContext& ctx) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s r3=0x%llX r4=0x%llX lr=0x%llX",
             name,
             (unsigned long long)ctx.r3.u64,
             (unsigned long long)ctx.r4.u64,
             (unsigned long long)ctx.lr);
    std::lock_guard<std::mutex> lk(g_lastImportsMutex);
    g_lastImports[g_lastImportsHead] = buf;
    g_lastImportsHead = (g_lastImportsHead + 1) % kLastImportsCap;
    if (g_lastImportsCount < kLastImportsCap) g_lastImportsCount++;
}

void DumpLastImports(const char* title) {
    std::lock_guard<std::mutex> lk(g_lastImportsMutex);
    int n = g_lastImportsCount; if (n == 0) return;
    LogRaw("---- %s (%d ultimos) ----", title, n);
    int start = (g_lastImportsHead - n + kLastImportsCap) % kLastImportsCap;
    for (int i = 0; i < n; i++) {
        int idx = (start + i) % kLastImportsCap;
        LogRaw("  [%2d] %s", i, g_lastImports[idx].c_str());
    }
    LogRaw("---- fim dos ultimos imports ----");
}

uint64_t NowMs() {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

struct BacktraceState { void** current; void** end; };

static _Unwind_Reason_Code UnwindCallback(struct _Unwind_Context* context, void* arg) {
    BacktraceState* state = static_cast<BacktraceState*>(arg);
    uintptr_t pc = _Unwind_GetIP(context);
    if (pc) {
        if (state->current == state->end) return _URC_END_OF_STACK;
        *state->current++ = reinterpret_cast<void*>(pc);
    }
    return _URC_NO_REASON;
}

static int CaptureBacktrace(void** buffer, int max) {
    BacktraceState state = { buffer, buffer + max };
    _Unwind_Backtrace(UnwindCallback, &state);
    return static_cast<int>(state.current - buffer);
}

uint32_t Get32(const uint8_t* b, uint32_t a) { uint32_t v; memcpy(&v,b+a,4); return __builtin_bswap32(v); }
uint16_t Get16(const uint8_t* b, uint32_t a) { uint16_t v; memcpy(&v,b+a,2); return __builtin_bswap16(v); }
void Put32(uint8_t* b, uint32_t a, uint32_t v) { v=__builtin_bswap32(v); memcpy(b+a,&v,4); }
void Put16(uint8_t* b, uint32_t a, uint16_t v) { v=__builtin_bswap16(v); memcpy(b+a,&v,2); }
void Put64(uint8_t* b, uint32_t a, uint64_t v) { v=__builtin_bswap64(v); memcpy(b+a,&v,8); }

std::string GetCStr(const uint8_t* b, uint32_t a, size_t max=260) {
    std::string r;
    for (size_t i=0;i<max;i++) { char c=(char)b[a+i]; if(!c) break; r.push_back((c>=0x20&&c<0x7F)?c:'?'); }
    return r;
}

uint32_t BumpAlloc(Bump& region, uint32_t size, uint32_t alignment) {
    std::lock_guard<std::mutex> lk(g_memMutex);
    if (alignment < 0x1000) alignment = 0x1000;
    uint64_t aligned = ((uint64_t)region.current + alignment - 1) & ~((uint64_t)alignment - 1);
    uint64_t sized   = ((uint64_t)size + 0xFFF) & ~(uint64_t)0xFFF;
    if (aligned + sized > region.end) return 0;
    region.current = (uint32_t)(aligned + sized);
    return (uint32_t)aligned;
}

bool Commit(uint64_t guest, uint64_t size, const char* what) {
    uint64_t start = guest & ~0xFFFull;
    uint64_t end   = (guest + size + 0xFFF) & ~0xFFFull;
    uint64_t len   = end - start;
    int rc = mprotect(g_base + start, len, PROT_READ|PROT_WRITE);
    if (rc != 0) {
        Log("ERRO mprotect(%s) guest=0x%llX-0x%llX errno=%d",
            what, (unsigned long long)start, (unsigned long long)end, errno);
        return false;
    }
    Log("MapRegions: %s guest=0x%llX-0x%llX (%llu MB) OK",
        what, (unsigned long long)start, (unsigned long long)end,
        (unsigned long long)(len >> 20));
    return true;
}

void Trace(const char* name, PPCContext& ctx) {
    if (g_stop.load()) throw BootStop{"parado pelo usuario"};
    uint64_t total = ++g_totalCalls;
    g_lastCallMs.store(NowMs(), std::memory_order_relaxed);
    uint64_t count;
    { std::lock_guard<std::mutex> lk(g_callsMutex); count = ++g_callCounts[name]; }
    { std::lock_guard<std::mutex> lk(g_stateMutex); g_lastImport = name; }
    PushLastImport(name, ctx);
    if ((count<=3||count==100||count==10000||count==1000000) && total<8000)
        Log("[import] %s #%llu r3=0x%llX r4=0x%llX lr=0x%llX",
            name, (unsigned long long)count,
            (unsigned long long)ctx.r3.u64, (unsigned long long)ctx.r4.u64,
            (unsigned long long)ctx.lr);
    if (count > 20000000ull) throw BootStop{std::string("importacao em laco: ")+name};
}

void SegvHandler(int signo, siginfo_t* info, void* ucv) {
    t_fault.fault_addr = (uint64_t)(uintptr_t)info->si_addr;
    t_fault.fault_address = 0;
    t_fault.signo   = signo;
    t_fault.si_code = info ? info->si_code : 0;
    ucontext_t* uc = (ucontext_t*)ucv;
#if defined(__aarch64__)
    t_fault.pc  = (uint64_t)uc->uc_mcontext.pc;
    t_fault.sp  = (uint64_t)uc->uc_mcontext.sp;
    t_fault.r1  = (uint64_t)uc->uc_mcontext.regs[1];
    t_fault.r2  = (uint64_t)uc->uc_mcontext.regs[2];
    t_fault.r13 = (uint64_t)uc->uc_mcontext.regs[13];
    t_fault.lr  = (uint64_t)uc->uc_mcontext.regs[30];
    t_fault.fault_address = (uint64_t)uc->uc_mcontext.fault_address;
#elif defined(__x86_64__)
    t_fault.pc  = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    t_fault.sp  = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
    t_fault.r1  = t_fault.sp; t_fault.r2 = 0; t_fault.r13 = 0; t_fault.lr = 0;
#endif
    if (t_fault.fault_addr == 0 && t_fault.fault_address != 0)
        t_fault.fault_addr = t_fault.fault_address;
    t_fault.pc_so_offset = 0; t_fault.so_name[0] = 0; t_fault.so_sym[0] = 0;
    Dl_info di{};
    if (dladdr((void*)(uintptr_t)t_fault.pc, &di) && di.dli_fbase) {
        t_fault.pc_so_offset = t_fault.pc - (uint64_t)(uintptr_t)di.dli_fbase;
        if (di.dli_fname) strncpy(t_fault.so_name, di.dli_fname, sizeof(t_fault.so_name)-1);
        if (di.dli_sname) strncpy(t_fault.so_sym,  di.dli_sname, sizeof(t_fault.so_sym)-1);
    }
    t_fault.bt_size = CaptureBacktrace(t_fault.bt, (int)(sizeof(t_fault.bt)/sizeof(t_fault.bt[0])));
    static const char sep[] = "==== SINAL ====\n";
    WriteRaw(sep, sizeof(sep)-1);
    WriteDec("signo=", signo); WriteDec("si_code=", t_fault.si_code);
    WriteHex("addr=0x", t_fault.fault_addr); WriteHex("pc=0x", t_fault.pc);
    WriteHex("lr=0x", t_fault.lr);
    if (t_fault.so_name[0]) { WriteStr("so="); WriteStr(t_fault.so_name); WriteStr("\n"); }
    if (t_fault.so_sym[0])  { WriteStr("sym="); WriteStr(t_fault.so_sym); WriteStr("\n"); }
    WriteHex("pc_so=+0x", t_fault.pc_so_offset);
    if (t_fault.bt_size > 0) {
        WriteStr("---- BACKTRACE nativo ----\n");
        for (int i = 0; i < t_fault.bt_size; i++) {
            WriteDec("#", i); WriteHex("  0x", (uint64_t)(uintptr_t)t_fault.bt[i]);
            Dl_info bdi{};
            if (dladdr(t_fault.bt[i], &bdi) && bdi.dli_fbase) {
                if (bdi.dli_fname) { WriteStr("  "); WriteStr(bdi.dli_fname); }
                if (bdi.dli_sname) { WriteStr("  "); WriteStr(bdi.dli_sname); }
                WriteHex("+0x", (uint64_t)(uintptr_t)t_fault.bt[i]-(uint64_t)(uintptr_t)bdi.dli_fbase);
            } else { WriteStr("  (?)"); }
            WriteStr("\n");
        }
        WriteStr("---- fim do backtrace ----\n");
    }
    signal(signo, SIG_DFL); raise(signo); _exit(139);
}

void InstallSignalHandler() {
    struct sigaction sa; memset(&sa,0,sizeof(sa));
    sa.sa_sigaction = SegvHandler;
    sa.sa_flags = SA_SIGINFO|SA_NODEFER|SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV,&sa,nullptr); sigaction(SIGBUS, &sa,nullptr);
    sigaction(SIGILL, &sa,nullptr); sigaction(SIGABRT,&sa,nullptr);
    sigaction(SIGTRAP,&sa,nullptr); sigaction(SIGFPE, &sa,nullptr);
    Log("Sinais instalados: SIGSEGV SIGBUS SIGILL SIGABRT SIGTRAP SIGFPE");
}

void TerminateHandler() {
    static const char msg[] = "==== TERMINATE ====\n"; WriteRaw(msg, sizeof(msg)-1);
    try {
        std::exception_ptr ep = std::current_exception();
        if (ep) {
            try { std::rethrow_exception(ep); }
            catch (const BootStop& b) { WriteStr("  BootStop: "); WriteStr(b.reason.c_str()); WriteStr("\n"); }
            catch (const std::exception& e) { WriteStr("  exception: "); WriteStr(e.what()); WriteStr("\n"); }
            catch (...) { WriteStr("  (desconhecida)\n"); }
        }
    } catch (...) {}
    std::abort();
}

void NewHandler() {
    static const char msg[] = "==== NEW HANDLER ====\n"; WriteRaw(msg, sizeof(msg)-1); std::abort();
}

bool ReserveArena() {
    void* m = mmap(nullptr, kArenaSize+0x10000, PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) { Log("ERRO ReserveArena"); return false; }
    g_base = (uint8_t*)m;
    Log("Memoria reservada em %p (host), guest base = 0x%llX", m, (unsigned long long)PPC_IMAGE_BASE);
    return true;
}

bool MapRegions() { return Commit(0, kArenaSize, "arena inteira"); }

bool LoadXex(const std::string& path, uint32_t& entry) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) { Log("ERRO LoadXex: nao achei %s", path.c_str()); return false; }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    Log("default.xex: %zu bytes", data.size());
    Image image = Image::ParseImage(data.data(), data.size());
    Log("base=0x%llX entrada=0x%llX secoes=%llu",
        (unsigned long long)image.base, (unsigned long long)image.entry_point,
        (unsigned long long)image.sections.size());
    if (image.base != PPC_IMAGE_BASE) { Log("ERRO LoadXex: base incorreta"); return false; }
    size_t copied = 0;
    for (const auto& s : image.sections) {
        if (!s.data || !s.size) continue;
        if (s.base < PPC_IMAGE_BASE || s.base+s.size > PPC_IMAGE_BASE+PPC_IMAGE_SIZE) continue;
        memcpy(g_base+s.base, s.data, s.size); copied += s.size;
    }
    Log("Copiados %zu bytes para a memoria do jogo", copied);
    entry = (uint32_t)image.entry_point;
    return true;
}

void InitFunctionTable() {
    size_t mapped = 0, skipped_guest = 0, skipped_null = 0;
    for (size_t i=0; PPCFuncMappings[i].guest!=0; i++) {
        uint64_t g = PPCFuncMappings[i].guest;
        if (!PPCFuncMappings[i].host) { skipped_null++; continue; }
        if (g >= PPC_CODE_BASE && g < PPC_CODE_BASE+PPC_CODE_SIZE) {
            PPC_LOOKUP_FUNC(g_base, g) = PPCFuncMappings[i].host; mapped++;
        } else { skipped_guest++; }
    }
    Log("Tabela de funcoes: %zu entradas (skip: %zu sem host, %zu fora)", mapped, skipped_null, skipped_guest);
}

void RunGuest(PPCFunc* fn, PPCContext& ctx) {
    { static const char s[] = "=== RunGuest: inicio ===\n"; WriteRaw(s, sizeof(s)-1); }
    try {
        fn(ctx, g_base);
        static const char s[] = "=== RunGuest: fim normal ===\n"; WriteRaw(s, sizeof(s)-1);
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_endReason = "a entrada do jogo retornou"; g_state = 2;
    } catch (const BootStop& s) {
        static const char ex[] = "=== RunGuest: BootStop ===\n"; WriteRaw(ex, sizeof(ex)-1);
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_endReason = s.reason; g_state = 2;
    } catch (const std::exception& e) {
        static const char ex[] = "=== RunGuest: std::exception ===\n"; WriteRaw(ex, sizeof(ex)-1);
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_endReason = std::string("excecao: ")+e.what(); g_state = 3;
    } catch (...) {
        static const char ex[] = "=== RunGuest: excecao desconhecida ===\n"; WriteRaw(ex, sizeof(ex)-1);
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_endReason = "excecao desconhecida"; g_state = 3;
    }
    g_finished.store(true);
}

struct StartArgs { std::string gameDir; std::string logPath; };

void* BootThread(void* raw) {
    std::unique_ptr<StartArgs> args((StartArgs*)raw);

    // fopen com "w" trunaca o arquivo. O open com O_APPEND NAO trunca,
    // so adiciona ao final — preservando o que o fopen escreveu.
    g_logFile = fopen(args->logPath.c_str(), "w");
    if (g_logFile) setvbuf(g_logFile, nullptr, _IONBF, 0);
    g_logFd = open(args->logPath.c_str(), O_WRONLY|O_CREAT|O_APPEND|O_SYNC, 0644);

    Log("=== BO1 runtime inicial (v16) ===");
    Log("Pasta: %s", args->gameDir.c_str());
    Log("PPC_IMAGE_BASE=0x%llX PPC_CODE_BASE=0x%llX",
        (unsigned long long)PPC_IMAGE_BASE, (unsigned long long)PPC_CODE_BASE);
    Log("kHeapStart=0x%llX kHeapEnd=0x%llX kPhysStart=0x%llX kPhysEnd=0x%llX",
        (unsigned long long)kHeapStart, (unsigned long long)kHeapEnd,
        (unsigned long long)kPhysStart, (unsigned long long)kPhysEnd);

    std::set_terminate(TerminateHandler);
    std::set_new_handler(NewHandler);

    InstallSignalHandler();
    uint32_t entry = 0;
    bool ok = ReserveArena() && MapRegions() && LoadXex(args->gameDir+"/default.xex", entry);
    if (!ok) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_endReason = "falha na preparacao"; g_state = 3;
        LogRaw("=== Fim: %s ===", g_endReason.c_str());
        g_finished.store(true); return nullptr;
    }

    g_blr_stub_addr = BumpAlloc(g_heap, 0x1000, 0x1000);
    if (g_blr_stub_addr) {
        uint32_t blr = __builtin_bswap32(0x4E800020u);
        memcpy(g_base + g_blr_stub_addr, &blr, 4);
        Log("blr stub em 0x%X", g_blr_stub_addr);
    }

    InitFunctionTable();
    PPCFunc* fn = PPC_LOOKUP_FUNC(g_base, entry);
    if (!fn) {
        Log("ERRO: entrada 0x%X sem funcao recompilada", entry);
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_endReason = "entrada sem funcao recompilada"; g_state = 3;
        g_finished.store(true); return nullptr;
    }

    uint32_t stack  = BumpAlloc(g_heap, 8*1024*1024, 0x10000);
    uint32_t pcr    = BumpAlloc(g_heap, 0x1000, 0x1000);
    uint32_t thread = BumpAlloc(g_heap, 0x1000, 0x1000);
    if (!stack||!pcr||!thread) {
        Log("ERRO: sem memoria para a pilha");
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_endReason = "sem memoria para a pilha"; g_state = 3;
        g_finished.store(true); return nullptr;
    }
    Put32(g_base, pcr+256, thread);
    g_base[pcr+268] = 0;

    PPCContext ctx{};
    ctx.fpscr.loadFromHost();
    ctx.r1.u64  = stack + 8*1024*1024 - 0x1000;
    ctx.r13.u64 = pcr;

    Log("Pilha=0x%X topo=0x%llX pcr=0x%X thread=0x%X entrada=0x%X",
        stack, (unsigned long long)ctx.r1.u64, pcr, thread, entry);
    Log("Chamando a entrada do jogo...");
    g_state = 1;
    g_lastCallMs.store(NowMs(), std::memory_order_relaxed);

    std::thread beat([](){
        while (!g_finished.load()) {
            for (int s=0; s<5 && !g_finished.load(); s++)
                std::this_thread::sleep_for(std::chrono::seconds(1));
            if (g_finished.load()) break;
            uint64_t secs = (NowMs() - g_lastCallMs.load(std::memory_order_relaxed)) / 1000ull;
            std::string imp; { std::lock_guard<std::mutex> lk(g_stateMutex); imp = g_lastImport; }
            LogRaw("[beat] %llus · chamadas: %llu · ultima: '%s'",
                   (unsigned long long)secs,
                   (unsigned long long)g_totalCalls.load(), imp.c_str());
        }
    });
    beat.detach();

    RunGuest(fn, ctx);

    std::string reason; { std::lock_guard<std::mutex> lk(g_stateMutex); reason=g_endReason; }
    Log("=== Fim: %s ===", reason.c_str());
    Log("Total de chamadas ao kernel: %llu", (unsigned long long)g_totalCalls.load());
    {
        std::lock_guard<std::mutex> lk(g_callsMutex);
        std::vector<std::pair<std::string,uint64_t>> items(g_callCounts.begin(),g_callCounts.end());
        std::sort(items.begin(),items.end(),[](const auto& a,const auto& b){return a.second>b.second;});
        Log("Funcoes do kernel chamadas (%zu diferentes):", items.size());
        for (size_t i=0;i<items.size()&&i<30;i++)
            Log("  %s x%llu", items[i].first.c_str(), (unsigned long long)items[i].second);
    }
    DumpLastImports("ultimos imports");
    return nullptr;
}

std::mutex g_tlsMutex;
uint32_t g_tlsNext = 0;
uint32_t g_tlsValues[256];
uint32_t g_nextHandle = 0x1000;

uint32_t AllocHandle() {
    std::lock_guard<std::mutex> lk(g_tlsMutex); uint32_t h = g_nextHandle; g_nextHandle += 4; return h;
}

// ---- Mapa de threads suspensas ----
// Usado pelo ExCreateThread (cria a thread suspensa) e pelo NtResumeThread
// (libera a thread). shared_ptr garante que o flag so e destruido quando
// ninguem mais o usa (nem a thread, nem o NtResumeThread).
std::mutex g_threadsMutex;
std::unordered_map<uint32_t, std::shared_ptr<std::atomic<bool>>> g_suspendedThreads;

} // namespace

// ---- funcoes do kernel ----

extern "C" void bo1_LogRaw(const char* fmt, ...) { (void)fmt; }

void bo1_import_stub(const char* name, PPCContext& ctx, uint8_t* /*base*/) {
    Trace(name, ctx); ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__KeQuerySystemTime) {
    Trace("KeQuerySystemTime",ctx);
    struct timeval tv; gettimeofday(&tv, nullptr);
    uint64_t ft = ((uint64_t)tv.tv_sec*10000000ull)+((uint64_t)tv.tv_usec*10ull)+116444736000000000ull;
    if (ctx.r3.u32) Put64(base, ctx.r3.u32, ft);
}
PPC_FUNC(__imp__KeQueryPerformanceFrequency) { Trace("KeQueryPerformanceFrequency",ctx); ctx.r3.u64=50000000ull; }
PPC_FUNC(__imp__KeGetCurrentProcessType)     { Trace("KeGetCurrentProcessType",ctx);     ctx.r3.u64=1; }

PPC_FUNC(__imp__KeTlsAlloc)   { Trace("KeTlsAlloc",ctx);   std::lock_guard<std::mutex> lk(g_tlsMutex); ctx.r3.u64=(g_tlsNext<256)?g_tlsNext++:0xFFFFFFFFu; }
PPC_FUNC(__imp__KeTlsFree)    { Trace("KeTlsFree",ctx);    ctx.r3.u64=1; }
PPC_FUNC(__imp__KeTlsGetValue){ Trace("KeTlsGetValue",ctx);std::lock_guard<std::mutex> lk(g_tlsMutex); ctx.r3.u64=(ctx.r3.u32<256)?g_tlsValues[ctx.r3.u32]:0; }
PPC_FUNC(__imp__KeTlsSetValue){ Trace("KeTlsSetValue",ctx);std::lock_guard<std::mutex> lk(g_tlsMutex); if(ctx.r3.u32<256) g_tlsValues[ctx.r3.u32]=ctx.r4.u32; ctx.r3.u64=1; }

PPC_FUNC(__imp__RtlInitializeCriticalSection)             { Trace("RtlInitializeCriticalSection",ctx);             ctx.r3.u64=0; }
PPC_FUNC(__imp__RtlInitializeCriticalSectionAndSpinCount) { Trace("RtlInitializeCriticalSectionAndSpinCount",ctx); ctx.r3.u64=0; }
PPC_FUNC(__imp__RtlEnterCriticalSection)                  { Trace("RtlEnterCriticalSection",ctx); }
PPC_FUNC(__imp__RtlLeaveCriticalSection)                  { Trace("RtlLeaveCriticalSection",ctx); }
PPC_FUNC(__imp__RtlTryEnterCriticalSection)               { Trace("RtlTryEnterCriticalSection",ctx); ctx.r3.u64=1; }

PPC_FUNC(__imp__NtAllocateVirtualMemory) {
    Trace("NtAllocateVirtualMemory",ctx);
    uint32_t ap=ctx.r3.u32, sp=ctx.r4.u32;
    uint32_t a=Get32(base,ap), s=Get32(base,sp);
    uint32_t r=a;
    if (a<kHeapStart||a>=kHeapEnd) r=BumpAlloc(g_heap,s,0x10000);
    if (!r) { ctx.r3.u64=0xC0000017u; return; }
    Put32(base,ap,r); Put32(base,sp,(s+0xFFF)&~0xFFFu); ctx.r3.u64=0;
}
PPC_FUNC(__imp__NtFreeVirtualMemory)       { Trace("NtFreeVirtualMemory",ctx);       ctx.r3.u64=0; }
PPC_FUNC(__imp__MmAllocatePhysicalMemoryEx){
    Trace("MmAllocatePhysicalMemoryEx",ctx);
    uint32_t al=ctx.r8.u32;
    uint32_t r=BumpAlloc(g_phys,ctx.r4.u32,al?al:0x1000);
    if (!r) LogRaw("[aviso] MmAllocatePhysicalMemoryEx FALHOU size=0x%X", ctx.r4.u32);
    ctx.r3.u64=r;
}
PPC_FUNC(__imp__MmFreePhysicalMemory)      { Trace("MmFreePhysicalMemory",ctx); }
PPC_FUNC(__imp__MmGetPhysicalAddress)      { Trace("MmGetPhysicalAddress",ctx);       ctx.r3.u64=ctx.r3.u32&0x1FFFFFFFu; }
PPC_FUNC(__imp__MmQueryAddressProtect)     { Trace("MmQueryAddressProtect",ctx);      ctx.r3.u64=4; }
PPC_FUNC(__imp__ExAllocatePool)            { Trace("ExAllocatePool",ctx);             ctx.r3.u64=BumpAlloc(g_heap,ctx.r3.u32,0x1000); }
PPC_FUNC(__imp__ExAllocatePoolTypeWithTag) { Trace("ExAllocatePoolTypeWithTag",ctx);  ctx.r3.u64=BumpAlloc(g_heap,ctx.r3.u32,0x1000); }
PPC_FUNC(__imp__ExFreePool)                { Trace("ExFreePool",ctx); }

PPC_FUNC(__imp__RtlInitAnsiString) {
    Trace("RtlInitAnsiString",ctx);
    uint32_t d=ctx.r3.u32, s=ctx.r4.u32, len=0;
    if (s) while(len<0xFFFE&&base[s+len]) len++;
    Put16(base,d,(uint16_t)len); Put16(base,d+2,(uint16_t)(s?len+1:0)); Put32(base,d+4,s);
}
PPC_FUNC(__imp__RtlInitUnicodeString) {
    Trace("RtlInitUnicodeString",ctx);
    uint32_t d=ctx.r3.u32, s=ctx.r4.u32, len=0;
    if (s) while(len<0xFFFC&&(base[s+len]||base[s+len+1])) len+=2;
    Put16(base,d,(uint16_t)len); Put16(base,d+2,(uint16_t)(s?len+2:0)); Put32(base,d+4,s);
}

PPC_FUNC(__imp__NtCreateEvent) {
    Trace("NtCreateEvent",ctx); if (ctx.r3.u32) Put32(base,ctx.r3.u32,AllocHandle()); ctx.r3.u64=0;
}
PPC_FUNC(__imp__NtCreateSemaphore) {
    Trace("NtCreateSemaphore",ctx); if (ctx.r3.u32) Put32(base,ctx.r3.u32,AllocHandle()); ctx.r3.u64=0;
}
PPC_FUNC(__imp__NtCreateMutant) {
    Trace("NtCreateMutant",ctx); if (ctx.r3.u32) Put32(base,ctx.r3.u32,AllocHandle()); ctx.r3.u64=0;
}
PPC_FUNC(__imp__NtDuplicateObject) {
    Trace("NtDuplicateObject",ctx); if (ctx.r5.u32) Put32(base,ctx.r5.u32,AllocHandle()); ctx.r3.u64=0;
}
PPC_FUNC(__imp__NtSetEvent)              { Trace("NtSetEvent",ctx);              ctx.r3.u64=0; }
PPC_FUNC(__imp__NtClearEvent)            { Trace("NtClearEvent",ctx);            ctx.r3.u64=0; }
PPC_FUNC(__imp__KeSetEvent)              { Trace("KeSetEvent",ctx);              ctx.r3.u64=0; }
PPC_FUNC(__imp__KeResetEvent)            { Trace("KeResetEvent",ctx);            ctx.r3.u64=0; }
PPC_FUNC(__imp__KeWaitForSingleObject)   { Trace("KeWaitForSingleObject",ctx);   ctx.r3.u64=0; }
PPC_FUNC(__imp__NtWaitForSingleObjectEx) { Trace("NtWaitForSingleObjectEx",ctx); ctx.r3.u64=0; }

// ExCreateThread: cria uma thread NATIVA SUSPENSA que executa o codigo
// recompilado. A thread so comeca a executar quando NtResumeThread for
// chamado com o handle correspondente. Isso e necessario porque o jogo
// preenche a estrutura em param DEPOIS de chamar ExCreateThread.
struct Bo1ThreadArgs {
    PPCFunc*  fn;
    uint32_t  param;
    uint32_t  tstack;
    uint32_t  tpcr;
};

PPC_FUNC(__imp__ExCreateThread) {
    Trace("ExCreateThread",ctx);
    // r3=handle* r4=stackSize r5=param r6=startAddr r7=flags
    uint32_t startAddr = ctx.r6.u32;
    uint32_t param     = ctx.r5.u32;

    PPCFunc* fn = nullptr;
    if (startAddr >= PPC_CODE_BASE && startAddr < PPC_CODE_BASE + PPC_CODE_SIZE)
        fn = PPC_LOOKUP_FUNC(g_base, startAddr);

    Log("[thread] ExCreateThread startAddr=0x%X fn=%p param=0x%X",
        startAddr, (void*)fn, param);

    uint32_t handle = AllocHandle();
    if (ctx.r3.u32) Put32(base, ctx.r3.u32, handle);

    if (fn) {
        uint32_t tstack = BumpAlloc(g_heap, 2*1024*1024, 0x10000);
        uint32_t tpcr   = BumpAlloc(g_heap, 0x1000, 0x1000);
        uint32_t tobj   = BumpAlloc(g_heap, 0x1000, 0x1000);

        if (tstack && tpcr && tobj) {
            Put32(g_base, tpcr+256, tobj);
            g_base[tpcr+268] = 0;

            // Cria o flag de suspensao (shared_ptr: thread e NtResumeThread
            // compartilham a posse; o ultimo a sair deleta).
            auto suspended = std::make_shared<std::atomic<bool>>(true);

            {
                std::lock_guard<std::mutex> lk(g_threadsMutex);
                g_suspendedThreads[handle] = suspended;
            }

            auto* targs = new Bo1ThreadArgs{fn, param, tstack, tpcr};

            std::thread([targs, suspended]() {
                // Espera o NtResumeThread liberar (suspended = false).
                while (suspended->load(std::memory_order_acquire))
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));

                PPCContext tctx{};
                tctx.fpscr.loadFromHost();
                tctx.r1.u64  = targs->tstack + 2*1024*1024 - 0x1000;
                tctx.r3.u64  = targs->param;
                tctx.r13.u64 = targs->tpcr;
                try { targs->fn(tctx, g_base); }
                catch (const BootStop&) {}
                catch (...) {}
                delete targs;
                // O shared_ptr cuida do suspended.
            }).detach();

            Log("[thread] thread criada suspensa: handle=0x%X stack=0x%X pcr=0x%X",
                handle, tstack, tpcr);
        } else {
            Log("[thread] ERRO: sem memoria para a pilha da thread");
            // targs nunca foi alocado neste caminho
        }
    } else {
        Log("[thread] AVISO: startAddr=0x%X sem funcao recompilada", startAddr);
    }

    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__KeSetAffinityThread)    { Trace("KeSetAffinityThread",ctx);    ctx.r3.u64=0; }
PPC_FUNC(__imp__KeSetBasePriorityThread){ Trace("KeSetBasePriorityThread",ctx); ctx.r3.u64=0; }

PPC_FUNC(__imp__RtlRaiseException) {
    Trace("RtlRaiseException",ctx);
    uint32_t er = ctx.r3.u32;
    if (er) {
        uint32_t code   = Get32(base, er + 0);
        uint32_t nparam = Get32(base, er + 24);
        LogRaw("[exception] RtlRaiseException r3=0x%X code=0x%X nparam=%u", er, code, nparam);
        uint32_t info[4]={0,0,0,0};
        for (uint32_t i=0;i<nparam&&i<4;i++) info[i]=Get32(base, er+28+i*4);
        LogRaw("[exception]   info: 0x%X 0x%X 0x%X 0x%X", info[0],info[1],info[2],info[3]);
    }
    ctx.r3.u64=0;
}

PPC_FUNC(__imp__NtCreateFile) {
    Trace("NtCreateFile",ctx);
    uint32_t attr=ctx.r5.u32; std::string path="?";
    if (attr) {
        uint32_t ns=Get32(base,attr+4);
        if (ns) {
            uint16_t len=Get16(base,ns); uint32_t buf=Get32(base,ns+4);
            if (buf) { path.clear(); for(uint16_t i=0;i<len&&i<260;i++){char c=(char)base[buf+i];path.push_back((c>=0x20&&c<0x7F)?c:'?');} }
        }
    }
    Log("[arquivo] NtCreateFile: %s", path.c_str());
    bool isCfg = path.find(".cfg") != std::string::npos
              || path.find(".CFG") != std::string::npos;
    if (isCfg) {
        if (ctx.r3.u32) Put32(base, ctx.r3.u32, AllocHandle());
        ctx.r3.u64 = 0; return;
    }
    ctx.r3.u64=0xC0000034u;
}

PPC_FUNC(__imp__NtReadFile) {
    Trace("NtReadFile",ctx);
    uint32_t io = ctx.r5.u32;
    if (io) { Put32(base, io, 0x80000005u); Put32(base, io+4, 0); }
    ctx.r3.u64 = 0x80000005u;
}

PPC_FUNC(__imp__NtQueryInformationFile) {
    Trace("NtQueryInformationFile",ctx);
    uint32_t io  = ctx.r4.u32;
    uint32_t buf = ctx.r5.u32;
    uint32_t cls = ctx.r7.u32;
    if (io) { Put32(base, io, 0); Put32(base, io+4, 0); }
    if (buf && cls == 5) {
        Put64(base, buf+0,  0);
        Put64(base, buf+8,  0);
        Put32(base, buf+16, 1);
        Put32(base, buf+20, 0);
        Put32(base, buf+24, 0);
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NtClose) { Trace("NtClose",ctx); ctx.r3.u64=0; }

PPC_FUNC(__imp__DbgPrint) {
    Trace("DbgPrint",ctx);
    Log("[DbgPrint] %s", GetCStr(base,ctx.r3.u32).c_str()); ctx.r3.u64=0;
}

PPC_FUNC(__imp__HalReturnToFirmware) {
    Trace("HalReturnToFirmware",ctx);
    static const char msg[] = "=== HalReturnToFirmware ===\n"; WriteRaw(msg, sizeof(msg)-1);
    throw BootStop{"o jogo chamou HalReturnToFirmware"};
}
PPC_FUNC(__imp__KeBugCheck) {
    Trace("KeBugCheck",ctx);
    static const char msg[] = "=== KeBugCheck ===\n"; WriteRaw(msg, sizeof(msg)-1);
    throw BootStop{"o jogo chamou KeBugCheck"};
}
PPC_FUNC(__imp__KeBugCheckEx) {
    Trace("KeBugCheckEx",ctx);
    static const char msg[] = "=== KeBugCheckEx ===\n"; WriteRaw(msg, sizeof(msg)-1);
    WriteHex("  r3=0x", ctx.r3.u32); WriteHex("  r4=0x", ctx.r4.u32);
    throw BootStop{"o jogo chamou KeBugCheckEx"};
}

PPC_FUNC(__imp__XexCheckExecutablePrivilege) { Trace("XexCheckExecutablePrivilege",ctx); ctx.r3.u64=1; }
PPC_FUNC(__imp__XexLoadImage)   { Trace("XexLoadImage",ctx);   ctx.r3.u64=0xC0000034u; }
PPC_FUNC(__imp__XexUnloadImage) { Trace("XexUnloadImage",ctx); ctx.r3.u64=0; }
PPC_FUNC(__imp__XexGetProcedureAddress) {
    Trace("XexGetProcedureAddress",ctx);
    if (ctx.r5.u32) Put32(base, ctx.r5.u32, g_blr_stub_addr);
    ctx.r3.u64=0xC0000263u;
}
PPC_FUNC(__imp__XexGetModuleHandle) { Trace("XexGetModuleHandle",ctx); ctx.r3.u64=0; }

PPC_FUNC(__imp__RtlNtStatusToDosError) {
    Trace("RtlNtStatusToDosError",ctx);
    uint32_t st=ctx.r3.u32, dos=87;
    if (st==0) dos=0;
    else if (st==0xC0000034u) dos=2;
    else if (st==0xC0000263u) dos=2;
    else if (st==0xC0000001u) dos=1;
    else if (st==0xC0000017u) dos=8;
    else if (st==0x80000005u) dos=38;
    ctx.r3.u64=dos;
}

PPC_FUNC(__imp__XamGetSystemVersion) { Trace("XamGetSystemVersion",ctx); ctx.r3.u64=0x020044C70000ull; }
PPC_FUNC(__imp__XamLoaderGetLaunchData) { Trace("XamLoaderGetLaunchData",ctx); ctx.r3.u64=0; }
PPC_FUNC(__imp__XamLoaderSetLaunchData) { Trace("XamLoaderSetLaunchData",ctx); ctx.r3.u64=0; }
PPC_FUNC(__imp__XamLoaderLaunchTitle)   { Trace("XamLoaderLaunchTitle",ctx);   ctx.r3.u64=0; }

PPC_FUNC(__imp__XGetVideoMode) {
    Trace("XGetVideoMode",ctx);
    uint32_t p=ctx.r3.u32;
    if (p) {
        Put32(base,p+0x00,1280); Put32(base,p+0x04,720);
        Put32(base,p+0x08,60);   Put32(base,p+0x0C,0x1);
        Put32(base,p+0x10,0);    Put32(base,p+0x14,0);
    }
    ctx.r3.u64=1;
}

PPC_FUNC(__imp__XMsgInProcessCall) { Trace("XMsgInProcessCall",ctx); ctx.r3.u64=0; }
PPC_FUNC(__imp__XamAlloc) { Trace("XamAlloc",ctx); ctx.r3.u64=BumpAlloc(g_heap,ctx.r4.u32,0x1000); }
PPC_FUNC(__imp__XamFree)  { Trace("XamFree",ctx);  ctx.r3.u64=0; }

PPC_FUNC(__imp__NetDll_XNetStartup) { Trace("NetDll_XNetStartup",ctx); ctx.r3.u64=0; }
PPC_FUNC(__imp__NetDll_WSAStartup)  { Trace("NetDll_WSAStartup",ctx);  ctx.r3.u64=0; }

PPC_FUNC(__imp__ObReferenceObjectByHandle) { Trace("ObReferenceObjectByHandle",ctx); ctx.r3.u64=0; }
PPC_FUNC(__imp__ObDereferenceObject)       { Trace("ObDereferenceObject",ctx); }
PPC_FUNC(__imp__MmQueryStatistics)         { Trace("MmQueryStatistics",ctx); ctx.r3.u64=0; }

// NtResumeThread: libera a thread suspensa criada pelo ExCreateThread.
// O handle e o que o jogo recebeu em *r3 do ExCreateThread.
PPC_FUNC(__imp__NtResumeThread) {
    Trace("NtResumeThread",ctx);
    uint32_t handle = ctx.r3.u32;
    std::shared_ptr<std::atomic<bool>> flag;
    {
        std::lock_guard<std::mutex> lk(g_threadsMutex);
        auto it = g_suspendedThreads.find(handle);
        if (it != g_suspendedThreads.end()) {
            flag = it->second;
            g_suspendedThreads.erase(it);
        }
    }
    if (flag) {
        flag->store(false, std::memory_order_release);
        Log("[thread] NtResumeThread: handle=0x%X desbloqueado", handle);
    } else {
        Log("[thread] NtResumeThread: handle=0x%X nao encontrado (ignorado)", handle);
    }
    ctx.r3.u64 = 0;
}

// --- JNI ---

extern "C" JNIEXPORT jstring JNICALL
Java_com_bo1recomp_NativeRuntime_nativeStart(JNIEnv* env, jclass, jstring gameDir, jstring logPath)
{
    if (g_started.exchange(true))
        return env->NewStringUTF("O runtime so pode ser iniciado uma vez. Feche e abra o app para repetir.");
    const char* gd = env->GetStringUTFChars(gameDir, nullptr);
    const char* lp = env->GetStringUTFChars(logPath, nullptr);
    auto* args = new StartArgs{gd, lp};
    env->ReleaseStringUTFChars(gameDir, gd);
    env->ReleaseStringUTFChars(logPath, lp);
    g_state = 1;
    pthread_attr_t attr; pthread_attr_init(&attr); pthread_attr_setstacksize(&attr, 128u*1024u*1024u);
    pthread_t t;
    if (pthread_create(&t, &attr, BootThread, args)!=0) {
        delete args; g_state=3;
        return env->NewStringUTF("Nao consegui criar a thread do runtime.");
    }
    pthread_detach(t); pthread_attr_destroy(&attr);
    return env->NewStringUTF("Runtime iniciado (v16). Acompanhe o log abaixo.");
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_bo1recomp_NativeRuntime_nativeState(JNIEnv* env, jclass)
{
    std::string text; int state=g_state.load();
    std::lock_guard<std::mutex> lk(g_stateMutex);
    if (state==0)      text="parado";
    else if (state==1) text="executando · chamadas: "+std::to_string(g_totalCalls.load())+" · ultima: "+g_lastImport;
    else               text=std::string(state==2?"terminou":"erro")+": "+g_endReason;
    return env->NewStringUTF(text.c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_com_bo1recomp_NativeRuntime_nativeStop(JNIEnv*, jclass) { g_stop=true; }

#endif // BO1_HAVE_GENERATED
