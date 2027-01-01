// a64_jit.cpp - Native x86_64 JIT backend for the PaymeBack ARM64 runtime,
// built on Dynarmic (A64 frontend, x64 backend).
//
// Dynarmic is licensed under 0BSD:
//   Copyright (c) 2017-2024 MerryMage and Dynarmic contributors
//   Full license: runtime/a64_jit/third_party/dynarmic/LICENSE
//
// Architecture:
// - 33-bit (8 GiB) fastmem arena with identity guest->host offset
//   (host_addr = arena_base + guest_va). All guest mappings live below 6.5 GiB.
// - Guest code is NEVER patched in memory. Soft code hooks, HLE thunks and the
//   sentinel return page are exposed to Dynarmic's translator via
//   MemoryReadCode() returning BRK on the main Jit. On BRK, Jit::Run() exits
//   cleanly and the outer C++ loop calls Python AFTER CPU state is flushed.
// - Original instructions at soft-hook addresses (and instructions Dynarmic
//   wants interpreted) run on a separate fallback Jit instance OUTSIDE Run(),
//   avoiding non-reentrancy and keeping callback register views coherent.
// - Per-slice guest JIT time is measured in C++ with std::chrono::steady_clock
//   and returned via out-params (zero Python in the hot loop). Native
//   spin-then-WaitOnAddress gates are also exposed and timed in C++.

#include <windows.h>
#pragma comment(lib, "synchronization.lib")
#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/interface/halt_reason.h"

namespace {

constexpr uint64_t ARENA_BITS = 33;
constexpr uint64_t ARENA_SIZE = (1ULL << ARENA_BITS);  // 8 GiB = 0x2_0000_0000
constexpr uint64_t PAGE_SZ = 4096;
constexpr size_t NUM_PAGES = static_cast<size_t>(ARENA_SIZE >> 12);

constexpr uint32_t BRK_THUNK_WORD = 0xD4200000;  // BRK #0
constexpr uint32_t BRK_HOOK_WORD  = 0xD4200020;  // BRK #1

// Unicorn-compatible constants (verified against unicorn 2.1.4 headers)
constexpr uint32_t UC_PROT_READ  = 1;
constexpr uint32_t UC_PROT_WRITE = 2;
constexpr uint32_t UC_PROT_EXEC  = 4;

constexpr uint32_t UC_MEM_READ_UNMAPPED  = 19;
constexpr uint32_t UC_MEM_WRITE_UNMAPPED = 20;
constexpr uint32_t UC_MEM_FETCH_UNMAPPED = 21;
constexpr uint32_t UC_MEM_WRITE_PROT     = 22;
constexpr uint32_t UC_MEM_READ_PROT      = 23;
constexpr uint32_t UC_MEM_FETCH_PROT     = 24;

using Dynarmic::HaltReason;

enum class TrapKind : int { None = 0, Brk = 1, Svc = 2, InsnInvalid = 3 };

#pragma pack(push, 8)
struct AjitCpuState {
    uint64_t x[31];      // X0..X30 (FP=X29 index 29, LR=X30 index 30)
    uint64_t sp;
    uint64_t pc;
    uint64_t tpidr;
    uint32_t pstate;     // NZCV bits 31..28
    uint32_t fpcr;
    uint32_t fpsr;
    uint32_t pad0;
    uint64_t v[64];      // Q0..Q31 as 2 x u64 little-endian each
};
#pragma pack(pop)

static_assert(sizeof(AjitCpuState) == 800, "AjitCpuState size mismatch");
static_assert(offsetof(AjitCpuState, v) == 288, "AjitCpuState v offset mismatch");

using CodeCbFn = void(__cdecl*)(uint64_t user, uint64_t addr, uint32_t size);
using IntrCbFn = void(__cdecl*)(uint64_t user, uint32_t intno);
using InsnCbFn = void(__cdecl*)(uint64_t user, uint64_t pc);
using MemCbFn  = void(__cdecl*)(uint64_t user, uint32_t access, uint64_t addr, uint64_t size, uint64_t value);

// Globals
uint8_t* g_arena = nullptr;
std::unique_ptr<std::atomic<uint8_t>[]> g_page_prot;
std::unique_ptr<Dynarmic::ExclusiveMonitor> g_monitor;
std::mutex g_init_mu;

std::mutex g_engines_mu;
std::vector<struct AjitEngine*> g_engines;
std::mutex g_proc_mu;
std::vector<bool> g_proc_used(256, false);

struct FastMutexEnt {
    uint64_t owner = 0;
    uint32_t count = 0;
    uint32_t waiters = 0;
};
// Guest pthread_mutex fast table, keyed by guest mutex address. Shared by all
// engines; guarded by an SRWLOCK so future native vCPU threads can use it too.
std::unordered_map<uint64_t, FastMutexEnt> g_fmutex;
SRWLOCK g_fmutex_mu = SRWLOCK_INIT;

// Native Vulkan bridge dispatch (function pointers provided by vk_bridge.dll
// once the bridge initializes). When set, vk* import thunks run fully in C++.
using VkDispatchArgsFn = int(__cdecl*)(const char*, const uint64_t*, uint32_t, uint64_t,
                                       void*, uint64_t, uint64_t, uint64_t*);
using VkDispatchFn = int(__cdecl*)(const char*, const uint64_t*, uint64_t,
                                   void*, uint64_t, uint64_t, uint64_t*);
std::atomic<VkDispatchArgsFn> g_vk_dispatch_args{nullptr};
std::atomic<VkDispatchFn> g_vk_dispatch{nullptr};

std::atomic<uint64_t> g_global_os_wait_ns{0};
std::atomic<uint64_t> g_total_jit_ns{0};

inline bool range_has_prot(uint64_t va, uint64_t size, uint8_t bit) {
    if (size == 0) return true;
    if (!g_arena || va >= ARENA_SIZE || size > ARENA_SIZE - va) return false;
    const uint64_t first = va >> 12, last = (va + size - 1) >> 12;
    for (uint64_t p = first; p <= last; ++p) {
        if ((g_page_prot[p].load(std::memory_order_relaxed) & bit) == 0) return false;
    }
    return true;
}

inline uint8_t page_prot_at(uint64_t va) {
    if (va >= ARENA_SIZE) return 0;
    return g_page_prot[va >> 12].load(std::memory_order_relaxed);
}

inline bool range_has_exec(uint64_t va, uint64_t size) {
    if (size == 0 || va >= ARENA_SIZE || size > ARENA_SIZE - va) return false;
    const uint64_t first = va >> 12, last = (va + size - 1) >> 12;
    for (uint64_t p = first; p <= last; ++p) {
        if (g_page_prot[p].load(std::memory_order_relaxed) & UC_PROT_EXEC) return true;
    }
    return false;
}

struct CbState {
    bool interp_pending = false;
    uint64_t interp_pc = 0;
    size_t interp_count = 0;

    bool fault_pending = false;
    uint32_t fault_access = 0;
    uint64_t fault_addr = 0;
    uint64_t fault_size = 0;
    uint64_t fault_value = 0;
    uint64_t fault_pc = 0;

    int trap_kind = 0;
    uint64_t trap_pc = 0;
    uint32_t svc_imm = 0;
};

// SEH guard for fastmem inline loads/stores: a guest access to a page inside the
// 8 GiB reserved arena that was never committed (MEM_COMMIT) raises a host
// EXCEPTION_ACCESS_VIOLATION inside JIT code. Catch it and convert it into a
// normal guest UC_HOOK_MEM_INVALID fault instead of killing the host process.
int seh_arena_filter(unsigned code, struct _EXCEPTION_POINTERS* ep,
                     uint64_t* out_guest_addr, uint32_t* out_rw) {
    if (code != EXCEPTION_ACCESS_VIOLATION || ep == nullptr || ep->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto* rec = ep->ExceptionRecord;
    if (rec->NumberParameters < 2 || g_arena == nullptr) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t fa = static_cast<uintptr_t>(rec->ExceptionInformation[1]);
    const uintptr_t a0 = reinterpret_cast<uintptr_t>(g_arena);
    if (fa < a0 || fa >= a0 + ARENA_SIZE) return EXCEPTION_CONTINUE_SEARCH;
    *out_guest_addr = static_cast<uint64_t>(fa - a0);
    *out_rw = static_cast<uint32_t>(rec->ExceptionInformation[0]);  // 0=read, 1=write, 8=exec
    return EXCEPTION_EXECUTE_HANDLER;
}

void fill_seh_fault(CbState& st, uint64_t guest_addr, uint32_t rw) {
    st.fault_pending = true;
    st.fault_addr = guest_addr;
    st.fault_size = 8;
    st.fault_value = 0;
    const uint32_t p = page_prot_at(guest_addr);
    if (rw == 1) {
        st.fault_access = (p & UC_PROT_WRITE) ? UC_MEM_WRITE_PROT : UC_MEM_WRITE_UNMAPPED;
    } else if (rw == 8) {
        st.fault_access = (p & UC_PROT_EXEC) ? UC_MEM_FETCH_PROT : UC_MEM_FETCH_UNMAPPED;
    } else {
        st.fault_access = (p & UC_PROT_READ) ? UC_MEM_READ_PROT : UC_MEM_READ_UNMAPPED;
    }
}

void run_main_jit_seh(Dynarmic::A64::Jit* j, CbState& st) {
    uint64_t seh_addr = 0;
    uint32_t seh_rw = 0;
    __try {
        j->Run();
    } __except (seh_arena_filter(GetExceptionCode(), GetExceptionInformation(), &seh_addr, &seh_rw)) {
        fill_seh_fault(st, seh_addr, seh_rw);
    }
}

void run_fb_step_seh(Dynarmic::A64::Jit* j, CbState& st) {
    uint64_t seh_addr = 0;
    uint32_t seh_rw = 0;
    __try {
        j->Step();
    } __except (seh_arena_filter(GetExceptionCode(), GetExceptionInformation(), &seh_addr, &seh_rw)) {
        fill_seh_fault(st, seh_addr, seh_rw);
    }
}

struct AjitEngine;

struct EngineCallbacks final : Dynarmic::A64::UserCallbacks {
    AjitEngine* eng;
    bool is_fallback;
    Dynarmic::A64::Jit* target = nullptr;
    CbState st;

    EngineCallbacks(AjitEngine* e, bool fb) : eng(e), is_fallback(fb) {}

    std::optional<uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override;
    uint8_t MemoryRead8(Dynarmic::A64::VAddr vaddr) override { return read<uint8_t>(vaddr); }
    uint16_t MemoryRead16(Dynarmic::A64::VAddr vaddr) override { return read<uint16_t>(vaddr); }
    uint32_t MemoryRead32(Dynarmic::A64::VAddr vaddr) override { return read<uint32_t>(vaddr); }
    uint64_t MemoryRead64(Dynarmic::A64::VAddr vaddr) override { return read<uint64_t>(vaddr); }
    Dynarmic::A64::Vector MemoryRead128(Dynarmic::A64::VAddr vaddr) override;
    void MemoryWrite8(Dynarmic::A64::VAddr vaddr, std::uint8_t value) override { write<uint8_t>(vaddr, value); }
    void MemoryWrite16(Dynarmic::A64::VAddr vaddr, std::uint16_t value) override { write<uint16_t>(vaddr, value); }
    void MemoryWrite32(Dynarmic::A64::VAddr vaddr, std::uint32_t value) override { write<uint32_t>(vaddr, value); }
    void MemoryWrite64(Dynarmic::A64::VAddr vaddr, std::uint64_t value) override { write<uint64_t>(vaddr, value); }
    void MemoryWrite128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value) override;

    bool MemoryWriteExclusive8(Dynarmic::A64::VAddr vaddr, uint8_t value, uint8_t expected) override {
        return excl_write<uint8_t>(vaddr, value, expected);
    }
    bool MemoryWriteExclusive16(Dynarmic::A64::VAddr vaddr, uint16_t value, uint16_t expected) override {
        return excl_write<uint16_t>(vaddr, value, expected);
    }
    bool MemoryWriteExclusive32(Dynarmic::A64::VAddr vaddr, uint32_t value, uint32_t expected) override {
        return excl_write<uint32_t>(vaddr, value, expected);
    }
    bool MemoryWriteExclusive64(Dynarmic::A64::VAddr vaddr, uint64_t value, uint64_t expected) override {
        return excl_write<uint64_t>(vaddr, value, expected);
    }
    bool MemoryWriteExclusive128(Dynarmic::A64::VAddr, Dynarmic::A64::Vector, Dynarmic::A64::Vector) override {
        return false;
    }
    bool IsReadOnlyMemory(Dynarmic::A64::VAddr) override { return false; }

    void InterpreterFallback(Dynarmic::A64::VAddr pc, size_t num_instructions) override;
    void CallSVC(std::uint32_t swi) override;
    void ExceptionRaised(Dynarmic::A64::VAddr pc, Dynarmic::A64::Exception exception) override;
    void InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op,
                                         Dynarmic::A64::VAddr value) override;
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override;
    std::uint64_t GetCNTPCT() override;

    void raise_fault(uint32_t unmapped, uint32_t prot, uint64_t addr, uint64_t size, uint64_t value);

private:
    template <typename T>
    T read(uint64_t addr) {
        T v{};
        if (range_has_prot(addr, sizeof(T), UC_PROT_READ)) {
            std::memcpy(&v, g_arena + addr, sizeof(T));
        } else {
            raise_fault(UC_MEM_READ_UNMAPPED, UC_MEM_READ_PROT, addr, sizeof(T), 0);
        }
        return v;
    }

    template <typename T>
    void write(uint64_t addr, T value) {
        if (range_has_prot(addr, sizeof(T), UC_PROT_WRITE)) {
            std::memcpy(g_arena + addr, &value, sizeof(T));
            if (range_has_exec(addr, sizeof(T)) && target) {
                target->InvalidateCacheRange(addr & ~3ULL, sizeof(T));
            }
        } else {
            uint64_t raw = 0;
            std::memcpy(&raw, &value, sizeof(T));
            raise_fault(UC_MEM_WRITE_UNMAPPED, UC_MEM_WRITE_PROT, addr, sizeof(T), raw);
        }
    }

    template <typename T>
    bool excl_write(uint64_t addr, T value, T expected) {
        if (!range_has_prot(addr, sizeof(T), UC_PROT_WRITE)) {
            raise_fault(UC_MEM_WRITE_UNMAPPED, UC_MEM_WRITE_PROT, addr, sizeof(T), 0);
            return false;
        }
        T cur = expected;
        bool ok = std::atomic_ref<T>(*reinterpret_cast<T*>(g_arena + addr))
                      .compare_exchange_strong(cur, value, std::memory_order_seq_cst);
        if (ok && range_has_exec(addr, sizeof(T)) && target) {
            target->InvalidateCacheRange(addr & ~3ULL, sizeof(T));
        }
        return ok;
    }
};

struct AjitEngine {
    int processor_id = 0;
    bool auto_proc = false;

    EngineCallbacks main_cbs;
    EngineCallbacks fb_cbs;
    std::unique_ptr<Dynarmic::A64::Jit> jit;
    std::unique_ptr<Dynarmic::A64::Jit> fb_jit;

    uint64_t tpidr_cell = 0;
    uint64_t fb_tpidr_cell = 0;

    uint64_t thunk_base = 0, thunk_size = 0;
    uint64_t fh_thunks[5] = {0, 0, 0, 0, 0};  // malloc, free, realloc, calloc, malloc_usable_size
    uint64_t sentinel_base = 0, sentinel_size = 0;
    bool fill_sentinel_brk = true;

    mutable std::shared_mutex soft_mu;
    std::unordered_set<uint64_t> soft_points;
    std::vector<std::pair<uint64_t, uint64_t>> soft_ranges;
    uint64_t soft_lo[64] = {0};
    uint64_t soft_hi[64] = {0};
    size_t soft_n = 0;

    std::atomic<bool> stop_flag{false};
    // Fast native import handlers (math/libm), registered by the runtime before
    // execution. Read-only during emulation, so lookups need no lock.
    std::unordered_map<uint64_t, int> fast_thunks;
    std::unordered_map<uint64_t, std::string> vk_thunks;
    uint32_t fast_calls = 0;
    bool coop_yielded = false;
    uint64_t cur_handle = 0;  // host handle of the guest thread currently running

    uint64_t cb_user = 0;
    CodeCbFn code_cb = nullptr;
    IntrCbFn intr_cb = nullptr;
    InsnCbFn insn_cb = nullptr;
    MemCbFn mem_cb = nullptr;

    uint64_t cycle_chunk = 262144;
    std::atomic<uint64_t> total_jit_ns{0};

    explicit AjitEngine(int pid) : processor_id(pid), main_cbs(this, false), fb_cbs(this, true) {
        soft_points.reserve(256);
    }

    ~AjitEngine() {
        // Jit instances hold raw pointers to callbacks and tpidr_cell; destroy first.
        fb_jit.reset();
        jit.reset();
    }

    void make_jits() {
        Dynarmic::A64::UserConfig conf{};
        conf.callbacks = &main_cbs;
        conf.processor_id = static_cast<size_t>(processor_id);
        conf.global_monitor = g_monitor.get();
        conf.optimizations = Dynarmic::all_safe_optimizations;
        conf.hook_data_cache_operations = false;
        conf.hook_isb = false;
        conf.hook_hint_instructions = false;
        conf.cntfrq_el0 = 19200000;
        conf.ctr_el0 = 0x8444c004;
        conf.dczid_el0 = 4;
        conf.tpidr_el0 = &tpidr_cell;
        conf.tpidrro_el0 = &tpidr_cell;
        conf.page_table = nullptr;
        conf.fastmem_pointer = reinterpret_cast<uintptr_t>(g_arena);
        conf.recompile_on_fastmem_failure = true;
        conf.fastmem_address_space_bits = ARENA_BITS;
        conf.silently_mirror_fastmem = false;
        conf.fastmem_exclusive_access = false;
        conf.recompile_on_exclusive_fastmem_failure = true;
        conf.define_unpredictable_behaviour = false;
        conf.wall_clock_cntpct = true;
        conf.check_halt_on_memory_access = true;
        conf.enable_cycle_counting = true;
        conf.code_cache_size = 256ULL * 1024ULL * 1024ULL;

        main_cbs.target = nullptr;  // assigned after construction
        jit = std::make_unique<Dynarmic::A64::Jit>(conf);
        main_cbs.target = jit.get();

        Dynarmic::A64::UserConfig fb_conf = conf;
        fb_conf.callbacks = &fb_cbs;
        fb_conf.tpidr_el0 = &fb_tpidr_cell;
        fb_conf.tpidrro_el0 = &fb_tpidr_cell;
        fb_jit = std::make_unique<Dynarmic::A64::Jit>(fb_conf);
        fb_cbs.target = fb_jit.get();
    }

    bool is_thunk_addr(uint64_t pc) const {
        return thunk_size && pc >= thunk_base && (pc - thunk_base) < thunk_size;
    }
    int fh_op_for_pc(uint64_t pc) const {
        if (!fh_thunks[0]) return -1;
        for (int i = 0; i < 5; ++i) {
            if (fh_thunks[i] == pc) return i;
        }
        return -1;
    }
    bool is_sentinel_addr(uint64_t pc) const {
        return sentinel_size && pc >= sentinel_base && (pc - sentinel_base) < sentinel_size;
    }
    bool is_soft_hook_addr(uint64_t pc) const {
        std::shared_lock<std::shared_mutex> lk(soft_mu);
        if (soft_points.find(pc) != soft_points.end()) return true;
        for (size_t i = 0; i < soft_n; ++i) {
            if (pc >= soft_lo[i] && pc <= soft_hi[i]) return true;
        }
        return false;
    }

    void clear_halt_clean(Dynarmic::A64::Jit* j) {
        // Never clear CacheInvalidation here: Jit::Run()'s entry check reads
        // halt_reason to trigger PerformRequestedCacheInvalidation(hr).
        j->ClearHalt(HaltReason::Step);
        j->ClearHalt(HaltReason::MemoryAbort);
        j->ClearHalt(HaltReason::UserDefined1);
        j->ClearHalt(HaltReason::UserDefined2);
        j->ClearHalt(HaltReason::UserDefined3);
    }

    void sync_main_to_fb(uint64_t pc) {
        fb_jit->SetRegisters(jit->GetRegisters());
        fb_jit->SetSP(jit->GetSP());
        fb_jit->SetPC(pc);
        fb_jit->SetPstate(jit->GetPstate());
        fb_jit->SetFpcr(jit->GetFpcr());
        fb_jit->SetFpsr(jit->GetFpsr());
        fb_jit->SetVectors(jit->GetVectors());
        fb_jit->ClearExclusiveState();
        fb_tpidr_cell = tpidr_cell;
    }

    void sync_fb_to_main() {
        jit->SetRegisters(fb_jit->GetRegisters());
        jit->SetSP(fb_jit->GetSP());
        jit->SetPC(fb_jit->GetPC());
        jit->SetPstate(fb_jit->GetPstate());
        jit->SetFpcr(fb_jit->GetFpcr());
        jit->SetFpsr(fb_jit->GetFpsr());
        jit->SetVectors(fb_jit->GetVectors());
        tpidr_cell = fb_tpidr_cell;
    }

    bool step_one_fallback(uint64_t pc) {
        sync_main_to_fb(pc);
        CbState& fs = fb_cbs.st;
        fs.fault_pending = false;
        fs.trap_kind = 0;
        fs.interp_pending = false;
        clear_halt_clean(fb_jit.get());
        run_fb_step_seh(fb_jit.get(), fs);
        if (fs.fault_pending) {
            CbState& ms = main_cbs.st;
            ms.fault_pending = true;
            ms.fault_access = fs.fault_access;
            ms.fault_addr = fs.fault_addr;
            ms.fault_size = fs.fault_size;
            ms.fault_value = fs.fault_value;
            ms.fault_pc = pc;
            return false;
        }
        if (fs.trap_kind != 0) {
            CbState& ms = main_cbs.st;
            ms.trap_kind = fs.trap_kind;
            ms.trap_pc = fs.trap_pc ? fs.trap_pc : pc;
            return false;
        }
        fs.interp_pending = false;
        sync_fb_to_main();
        return true;
    }

    bool run_interp_batch(uint64_t pc, size_t count) {
        sync_main_to_fb(pc);
        for (size_t i = 0; i < count; ++i) {
            CbState& fs = fb_cbs.st;
            fs.fault_pending = false;
            fs.trap_kind = 0;
            fs.interp_pending = false;
            clear_halt_clean(fb_jit.get());
            run_fb_step_seh(fb_jit.get(), fs);
            if (fs.fault_pending) {
                uint64_t fpc = fb_jit->GetPC();
                sync_fb_to_main();
                CbState& ms = main_cbs.st;
                ms.fault_pending = true;
                ms.fault_access = fs.fault_access;
                ms.fault_addr = fs.fault_addr;
                ms.fault_size = fs.fault_size;
                ms.fault_value = fs.fault_value;
                ms.fault_pc = fpc;
                return false;
            }
            if (fs.trap_kind != 0) {
                int tk = fs.trap_kind;
                uint64_t tpc = fs.trap_pc;
                sync_fb_to_main();
                main_cbs.st.trap_kind = tk;
                main_cbs.st.trap_pc = tpc;
                return true;
            }
            fs.interp_pending = false;
        }
        sync_fb_to_main();
        return true;
    }
};

std::optional<uint32_t> EngineCallbacks::MemoryReadCode(Dynarmic::A64::VAddr vaddr) {
    if (!range_has_prot(vaddr, 4, UC_PROT_EXEC)) return std::nullopt;
    if (!is_fallback) {
        if (eng->thunk_size && vaddr >= eng->thunk_base && (vaddr - eng->thunk_base) < eng->thunk_size) {
            return BRK_THUNK_WORD;
        }
        if (eng->fill_sentinel_brk && eng->sentinel_size &&
            vaddr >= eng->sentinel_base && (vaddr - eng->sentinel_base) < eng->sentinel_size) {
            return BRK_THUNK_WORD;
        }
        std::shared_lock<std::shared_mutex> lk(eng->soft_mu);
        if (eng->soft_points.find(vaddr) != eng->soft_points.end()) return BRK_HOOK_WORD;
        for (size_t i = 0; i < eng->soft_n; ++i) {
            if (vaddr >= eng->soft_lo[i] && vaddr <= eng->soft_hi[i]) return BRK_HOOK_WORD;
        }
    }
    uint32_t w = 0;
    std::memcpy(&w, g_arena + vaddr, 4);
    return w;
}

Dynarmic::A64::Vector EngineCallbacks::MemoryRead128(Dynarmic::A64::VAddr vaddr) {
    Dynarmic::A64::Vector v{0, 0};
    if (range_has_prot(vaddr, 16, UC_PROT_READ)) {
        std::memcpy(v.data(), g_arena + vaddr, 16);
    } else {
        raise_fault(UC_MEM_READ_UNMAPPED, UC_MEM_READ_PROT, vaddr, 16, 0);
    }
    return v;
}

void EngineCallbacks::MemoryWrite128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value) {
    if (range_has_prot(vaddr, 16, UC_PROT_WRITE)) {
        std::memcpy(g_arena + vaddr, value.data(), 16);
        if (range_has_exec(vaddr, 16) && target) target->InvalidateCacheRange(vaddr & ~3ULL, 16);
    } else {
        raise_fault(UC_MEM_WRITE_UNMAPPED, UC_MEM_WRITE_PROT, vaddr, 16, value[0]);
    }
}

void EngineCallbacks::InterpreterFallback(Dynarmic::A64::VAddr pc, size_t num_instructions) {
    st.interp_pending = true;
    st.interp_pc = pc;
    st.interp_count = num_instructions;
    // EmitTerminalImpl(Interpret) will immediately call ReturnFromRunCode which
    // flushes all registers to JitState and returns from Jit::Run().
}

void EngineCallbacks::CallSVC(std::uint32_t swi) {
    uint64_t pc_now = target->GetPC();
    uint64_t svc_pc = pc_now >= 4 ? pc_now - 4 : pc_now;
    // Locate exact SVC word around current PC (SetPC(pc+4) precedes CallSupervisor)
    bool found = false;
    for (int off = 0; off >= -64; off -= 4) {
        uint64_t cand = pc_now + static_cast<uint64_t>(off);
        if (range_has_prot(cand, 4, UC_PROT_READ)) {
            uint32_t w = 0;
            std::memcpy(&w, g_arena + cand, 4);
            if ((w & 0xFFE0001F) == 0xD4000001) { svc_pc = cand; found = true; break; }
        }
    }
    (void)found;
    st.trap_kind = static_cast<int>(TrapKind::Svc);
    st.trap_pc = svc_pc;
    st.svc_imm = swi;
    target->HaltExecution(Dynarmic::HaltReason::UserDefined1);
}

void EngineCallbacks::ExceptionRaised(Dynarmic::A64::VAddr pc, Dynarmic::A64::Exception exception) {
    using Dynarmic::A64::Exception;
    switch (exception) {
        case Exception::Breakpoint:
            st.trap_kind = static_cast<int>(TrapKind::Brk);
            st.trap_pc = pc;
            target->HaltExecution(Dynarmic::HaltReason::UserDefined1);
            break;
        case Exception::NoExecuteFault:
            target->SetPC(pc);
            st.fault_pending = true;
            st.fault_access = (page_prot_at(pc) == 0) ? UC_MEM_FETCH_UNMAPPED : UC_MEM_FETCH_PROT;
            st.fault_addr = pc;
            st.fault_size = 4;
            st.fault_value = 0;
            st.fault_pc = pc;
            target->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
            break;
        case Exception::WaitForInterrupt:
        case Exception::WaitForEvent:
        case Exception::SendEvent:
        case Exception::SendEventLocal:
        case Exception::Yield:
            break;
        default:
            st.trap_kind = static_cast<int>(TrapKind::InsnInvalid);
            st.trap_pc = pc;
            target->HaltExecution(Dynarmic::HaltReason::UserDefined1);
            break;
    }
}

void EngineCallbacks::InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op,
                                                      Dynarmic::A64::VAddr value) {
    using Dynarmic::A64::InstructionCacheOperation;
    if (op == InstructionCacheOperation::InvalidateByVAToPoU) {
        uint64_t lo = value & ~63ULL;
        target->InvalidateCacheRange(lo, 64);
    } else {
        target->ClearCache();
    }
}

std::uint64_t EngineCallbacks::GetTicksRemaining() {
    return eng->cycle_chunk;
}

std::uint64_t EngineCallbacks::GetCNTPCT() {
    static LARGE_INTEGER s_freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER ctr;
    QueryPerformanceCounter(&ctr);
    const double f = static_cast<double>(s_freq.QuadPart);
    return f > 0.0 ? static_cast<uint64_t>((static_cast<double>(ctr.QuadPart) * 19200000.0) / f) : 0ULL;
}

void EngineCallbacks::raise_fault(uint32_t unmapped, uint32_t prot, uint64_t addr,
                                  uint64_t size, uint64_t value) {
    if (!st.fault_pending) {
        st.fault_pending = true;
        st.fault_access = (page_prot_at(addr) == 0) ? unmapped : prot;
        st.fault_addr = addr;
        st.fault_size = size;
        st.fault_value = value;
        st.fault_pc = target ? target->GetPC() : 0;
    }
    if (target) target->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
}

void init_arena_once_locked() {
    if (g_arena) return;
    void* base = VirtualAlloc(nullptr, ARENA_SIZE, MEM_RESERVE, PAGE_NOACCESS);
    if (!base) {
        // Retry with a hint near low 8 GB range; VirtualAlloc handles any high base via r13 + addr
        base = VirtualAlloc(nullptr, ARENA_SIZE, MEM_RESERVE, PAGE_READWRITE);
        if (!base) {
            MessageBoxA(nullptr, "a64_jit: failed to reserve 8 GiB fastmem arena", "a64_jit", MB_ICONERROR);
            ExitProcess(3);
        }
    }
    g_arena = static_cast<uint8_t*>(base);
    g_page_prot = std::make_unique<std::atomic<uint8_t>[]>(NUM_PAGES);
    for (size_t i = 0; i < NUM_PAGES; ++i) g_page_prot[i].store(0, std::memory_order_relaxed);
    g_monitor = std::make_unique<Dynarmic::ExclusiveMonitor>(256);
}

int allocate_proc_id(bool& is_auto) {
    std::lock_guard<std::mutex> lk(g_proc_mu);
    for (size_t i = 0; i < g_proc_used.size(); ++i) {
        if (!g_proc_used[i]) {
            g_proc_used[i] = true;
            is_auto = true;
            return static_cast<int>(i);
        }
    }
    return 0;
}

using Clock = std::chrono::steady_clock;

inline uint64_t steady_us_now() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

inline void get_state_impl(AjitEngine* e, AjitCpuState* out) {
    auto regs = e->jit->GetRegisters();
    for (int i = 0; i < 31; ++i) out->x[i] = regs[i];
    out->sp = e->jit->GetSP();
    out->pc = e->jit->GetPC();
    out->tpidr = e->tpidr_cell;
    out->pstate = e->jit->GetPstate();
    out->fpcr = e->jit->GetFpcr();
    out->fpsr = e->jit->GetFpsr();
    out->pad0 = 0;
    auto vecs = e->jit->GetVectors();
    for (int i = 0; i < 32; ++i) {
        out->v[2 * i] = vecs[i][0];
        out->v[2 * i + 1] = vecs[i][1];
    }
}

inline void set_state_impl(AjitEngine* e, const AjitCpuState* in) {
    std::array<uint64_t, 31> regs{};
    for (int i = 0; i < 31; ++i) regs[i] = in->x[i];
    e->jit->SetRegisters(regs);
    e->jit->SetSP(in->sp);
    e->jit->SetPC(in->pc);
    e->tpidr_cell = in->tpidr;
    e->jit->SetPstate(in->pstate);
    e->jit->SetFpcr(in->fpcr);
    e->jit->SetFpsr(in->fpsr);
    std::array<Dynarmic::A64::Vector, 32> vecs{};
    for (int i = 0; i < 32; ++i) vecs[i] = {in->v[2 * i], in->v[2 * i + 1]};
    e->jit->SetVectors(vecs);
}

// ---------------------------------------------------------------------------
// C++ fast guest heap (malloc/free/realloc/calloc handled directly on BRK in
// ajit_emu_start with zero Python callback). Lives in its own guest VA window
// above SENTINEL so pointers never mix with the Python heap; any realloc/free
// on a non-fast-heap pointer falls back to the normal Python thunk handler.
// Header (16 bytes) sits immediately before the 16-byte-aligned payload.
// ---------------------------------------------------------------------------
constexpr uint32_t FH_MAGIC = 0xF4554801u;
constexpr uint32_t FH_FREE_BIT = 0x80000000u;

struct FhHdr {
    uint32_t magic;
    uint32_t cls_flags;  // low bits: small class (1..256) or 0 for large; bit31: free
    uint64_t cap;        // usable payload capacity in bytes
};
static_assert(sizeof(FhHdr) == 16, "FhHdr must be 16 bytes");

struct FastHeapState {
    bool enabled = false;
    uint64_t base = 0, size = 0;
    uint64_t bump_rel = 0, committed = 0;
    std::map<uint64_t, uint64_t> free_addr;      // free payload start -> capacity
    std::multimap<uint64_t, uint64_t> free_sz;   // capacity -> free payload start
    std::mutex mu;
    uint64_t n_malloc = 0, n_free = 0, n_realloc = 0, n_fallback = 0, n_live = 0;
    // Payload bytes currently allocated (block capacity, header excluded) and
    // its high-water mark: tells a genuine transient peak apart from a reuse bug.
    uint64_t bytes_live = 0, peak_live = 0;
};

FastHeapState g_fh;

inline void fh_ensure_committed(uint64_t need_rel) {
    const uint64_t chunk = 4ULL << 20;  // 4 MiB chunks
    uint64_t target = ((need_rel + chunk - 1) / chunk) * chunk;
    if (target > g_fh.size) target = g_fh.size;
    if (target <= g_fh.committed) return;
    void* r = VirtualAlloc(g_arena + g_fh.base + g_fh.committed,
                           static_cast<size_t>(target - g_fh.committed),
                           MEM_COMMIT, PAGE_READWRITE);
    if (!r) return;
    const uint64_t p0 = (g_fh.base + g_fh.committed) >> 12;
    const uint64_t p1 = (g_fh.base + target + PAGE_SZ - 1) >> 12;
    for (uint64_t p = p0; p < p1 && p < NUM_PAGES; ++p) {
        g_page_prot[p].store(static_cast<uint8_t>(UC_PROT_READ | UC_PROT_WRITE | UC_PROT_EXEC),
                             std::memory_order_relaxed);
    }
    g_fh.committed = target;
}

inline bool fh_hdr_read(uint64_t p, FhHdr& h) {
    if (!g_fh.enabled || p < g_fh.base + 16 || p - 16 >= g_fh.base + g_fh.committed) return false;
    std::memcpy(&h, g_arena + p - 16, sizeof(h));
    return h.magic == FH_MAGIC;
}

// Free block geometry: [FhHdr (16B)][payload (cap B)], all 16-byte multiples.
// A block (p, cap) ends at p+cap; the next block's header is at p+cap and its
// payload at p+cap+16. Merging two adjacent free blocks absorbs the 16B header.

inline void fh_map_remove_locked(uint64_t p, uint64_t cap) {
    g_fh.free_addr.erase(p);
    auto it = g_fh.free_sz.lower_bound(cap);
    while (it != g_fh.free_sz.end() && it->first == cap) {
        if (it->second == p) {
            g_fh.free_sz.erase(it);
            return;
        }
        ++it;
    }
}

inline void fh_map_insert_locked(uint64_t p, uint64_t cap) {
    g_fh.free_addr.emplace(p, cap);
    g_fh.free_sz.emplace(cap, p);
}

inline void fh_track_alloc_locked(uint64_t cap) {
    g_fh.n_live++;
    g_fh.bytes_live += cap;
    if (g_fh.bytes_live > g_fh.peak_live) g_fh.peak_live = g_fh.bytes_live;
}

uint64_t fh_malloc_locked(uint64_t sz) {
    if (sz > (1ULL << 30)) return 0;  // >1 GiB single block: let Python heap try
    const uint64_t need = (sz < 32 ? 32 : (sz + 15) & ~15ULL);
    uint64_t cap = need;
    uint64_t p = 0;

    // Best-fit from size-ordered free list (with splitting of large remainders).
    auto it = g_fh.free_sz.lower_bound(need);
    if (it != g_fh.free_sz.end()) {
        p = it->second;
        cap = it->first;
        fh_map_remove_locked(p, cap);
        if (cap >= need + 48) {
            const uint64_t rp = p + need + 16;
            const uint64_t rcap = cap - need - 16;
            FhHdr rh{FH_MAGIC, FH_FREE_BIT, rcap};
            std::memcpy(g_arena + rp - 16, &rh, sizeof(rh));
            fh_map_insert_locked(rp, rcap);
            cap = need;
        }
        FhHdr h{FH_MAGIC, 0, cap};
        std::memcpy(g_arena + p - 16, &h, sizeof(h));
        fh_track_alloc_locked(cap);
        return p;
    }

    // Bump-allocate from fresh committed arena pages.
    const uint64_t hdr_va = (g_fh.base + g_fh.bump_rel + 15) & ~15ULL;
    p = hdr_va + 16;
    const uint64_t end_va = p + need;
    if (end_va > g_fh.base + g_fh.size) return 0;
    fh_ensure_committed(end_va - g_fh.base);
    if (end_va > g_fh.base + g_fh.committed) return 0;
    g_fh.bump_rel = end_va - g_fh.base;
    FhHdr h{FH_MAGIC, 0, need};
    std::memcpy(g_arena + hdr_va, &h, sizeof(h));
    fh_track_alloc_locked(need);
    return p;
}

inline void fh_track_free_locked(uint64_t cap) {
    g_fh.n_live--;
    g_fh.bytes_live = g_fh.bytes_live >= cap ? g_fh.bytes_live - cap : 0;
}

bool fh_free_locked(uint64_t p, FhHdr& h) {
    if (!fh_hdr_read(p, h) || (h.cls_flags & FH_FREE_BIT)) return false;
    uint64_t cap = h.cap;
    // Account only the block being freed; its payload bytes were added when it
    // was allocated. Coalesced neighbours were already accounted at free time.
    fh_track_free_locked(cap);
    g_fh.n_free++;
    FhHdr fh{FH_MAGIC, FH_FREE_BIT, cap};
    std::memcpy(g_arena + p - 16, &fh, sizeof(fh));

    // Coalesce with following free block if physically adjacent.
    const uint64_t next_q = p + cap + 16;
    auto it_next = g_fh.free_addr.find(next_q);
    if (it_next != g_fh.free_addr.end()) {
        const uint64_t ncap = it_next->second;
        FhHdr nh{};
        if (fh_hdr_read(next_q, nh) && (nh.cls_flags & FH_FREE_BIT)) {
            fh_map_remove_locked(next_q, ncap);
            cap += 16 + ncap;
        }
    }

    // Coalesce with previous free block if physically adjacent.
    auto it_low = g_fh.free_addr.lower_bound(p);
    if (it_low != g_fh.free_addr.begin()) {
        auto it_prev = it_low;
        --it_prev;
        if (it_prev->first + it_prev->second + 16 == p) {
            const uint64_t qp = it_prev->first, qcap = it_prev->second;
            fh_map_remove_locked(qp, qcap);
            p = qp;
            cap = qcap + 16 + cap;
        }
    }

    FhHdr out_h{FH_MAGIC, FH_FREE_BIT, cap};
    std::memcpy(g_arena + p - 16, &out_h, sizeof(out_h));
    fh_map_insert_locked(p, cap);
    return true;
}

// ---------------------------------------------------------------------------
// Native fast-path handlers for hot imported math symbols. These execute
// directly in the BRK trap handler without round-tripping through Python.
// ---------------------------------------------------------------------------
enum FastMathId : int {
    FM_NONE = 0,
    FM_ACOSF, FM_ASINF, FM_ATANF, FM_SINF, FM_COSF, FM_TANF,
    FM_SINHF, FM_COSHF, FM_TANHF, FM_ASINHF, FM_ACOSHF, FM_ATANHF,
    FM_EXPF, FM_EXP2F, FM_EXPM1F, FM_LOGF, FM_LOG2F, FM_LOG10F, FM_LOG1PF,
    FM_SQRTF, FM_CBRTF, FM_FABSF, FM_FLOORF, FM_CEILF, FM_ROUNDF, FM_TRUNCF,
    FM_RINTF, FM_NEARBYINTF, FM_LGAMMAF, FM_TGAMMAF, FM_ERFF, FM_ERFCF,
    FM_FMODF, FM_POWF, FM_ATAN2F, FM_HYPOTF, FM_COPYSIGNF, FM_FMAXF, FM_FMINF,
    FM_FDIMF, FM_REMAINDERF, FM_NEXTAFTERF,
    FM_LROUNDF, FM_LLROUNDF, FM_LRINTF, FM_LLRINTF,
    FM_LROUND, FM_LLROUND, FM_LRINT, FM_LLRINT,
    FM_FREXPF, FM_FREXP, FM_LDEXPF, FM_LDEXP, FM_SCALBNF, FM_SCALBN,
    FM_SINCOSF, FM_SINCOS,
    FM_SIN, FM_COS, FM_TAN, FM_ASIN, FM_ACOS, FM_ATAN,
    FM_SINH, FM_COSH, FM_TANH, FM_ASINH, FM_ACOSH, FM_ATANH,
    FM_EXP, FM_EXP2, FM_EXPM1, FM_LOG, FM_LOG2, FM_LOG10, FM_LOG1P,
    FM_SQRT, FM_CBRT, FM_FABS, FM_FLOOR, FM_CEIL, FM_ROUND, FM_TRUNC,
    FM_RINT, FM_NEARBYINT, FM_LGAMMA, FM_TGAMMA, FM_ERF, FM_ERFC,
    FM_ATAN2, FM_POW, FM_HYPOT, FM_FMOD, FM_COPYSIGN, FM_FMAX, FM_FMIN,
    FM_FDIM, FM_REMAINDER, FM_NEXTAFTER,
    FM_ISNANF, FM_ISINFF, FM_FINITEF, FM_SIGNBITF,
    FM_ISNAN, FM_ISINF, FM_FINITE, FM_SIGNBIT,
    FM_PTHREAD_MUTEX_LOCK, FM_PTHREAD_MUTEX_TRYLOCK,
    FM_PTHREAD_MUTEX_UNLOCK, FM_PTHREAD_MUTEX_INIT
};

FastMathId fast_math_id(const char* n) {
    struct Entry { const char* name; FastMathId id; };
    static const Entry kEntries[] = {
        {"acosf", FM_ACOSF}, {"asinf", FM_ASINF}, {"atanf", FM_ATANF},
        {"sinf", FM_SINF}, {"cosf", FM_COSF}, {"tanf", FM_TANF},
        {"sinhf", FM_SINHF}, {"coshf", FM_COSHF}, {"tanhf", FM_TANHF},
        {"asinhf", FM_ASINHF}, {"acoshf", FM_ACOSHF}, {"atanhf", FM_ATANHF},
        {"expf", FM_EXPF}, {"exp2f", FM_EXP2F}, {"expm1f", FM_EXPM1F},
        {"logf", FM_LOGF}, {"log2f", FM_LOG2F}, {"log10f", FM_LOG10F},
        {"log1pf", FM_LOG1PF}, {"sqrtf", FM_SQRTF}, {"cbrtf", FM_CBRTF},
        {"fabsf", FM_FABSF}, {"floorf", FM_FLOORF}, {"ceilf", FM_CEILF},
        {"roundf", FM_ROUNDF}, {"truncf", FM_TRUNCF}, {"rintf", FM_RINTF},
        {"nearbyintf", FM_NEARBYINTF}, {"lgammaf", FM_LGAMMAF},
        {"tgammaf", FM_TGAMMAF}, {"erff", FM_ERFF}, {"erfcf", FM_ERFCF},
        {"fmodf", FM_FMODF}, {"powf", FM_POWF}, {"atan2f", FM_ATAN2F},
        {"hypotf", FM_HYPOTF}, {"copysignf", FM_COPYSIGNF},
        {"fmaxf", FM_FMAXF}, {"fminf", FM_FMINF}, {"fdimf", FM_FDIMF},
        {"remainderf", FM_REMAINDERF}, {"nextafterf", FM_NEXTAFTERF},
        {"lroundf", FM_LROUNDF}, {"llroundf", FM_LLROUNDF},
        {"lrintf", FM_LRINTF}, {"llrintf", FM_LLRINTF},
        {"lround", FM_LROUND}, {"llround", FM_LLROUND},
        {"lrint", FM_LRINT}, {"llrint", FM_LLRINT},
        {"frexpf", FM_FREXPF}, {"frexp", FM_FREXP},
        {"ldexpf", FM_LDEXPF}, {"ldexp", FM_LDEXP},
        {"scalbnf", FM_SCALBNF}, {"scalbn", FM_SCALBN},
        {"sincosf", FM_SINCOSF}, {"sincos", FM_SINCOS},
        {"sin", FM_SIN}, {"cos", FM_COS}, {"tan", FM_TAN},
        {"asin", FM_ASIN}, {"acos", FM_ACOS}, {"atan", FM_ATAN},
        {"sinh", FM_SINH}, {"cosh", FM_COSH}, {"tanh", FM_TANH},
        {"asinh", FM_ASINH}, {"acosh", FM_ACOSH}, {"atanh", FM_ATANH},
        {"exp", FM_EXP}, {"exp2", FM_EXP2}, {"expm1", FM_EXPM1},
        {"log", FM_LOG}, {"log2", FM_LOG2}, {"log10", FM_LOG10},
        {"log1p", FM_LOG1P}, {"sqrt", FM_SQRT}, {"cbrt", FM_CBRT},
        {"fabs", FM_FABS}, {"floor", FM_FLOOR}, {"ceil", FM_CEIL},
        {"round", FM_ROUND}, {"trunc", FM_TRUNC}, {"rint", FM_RINT},
        {"nearbyint", FM_NEARBYINT}, {"lgamma", FM_LGAMMA},
        {"tgamma", FM_TGAMMA}, {"erf", FM_ERF}, {"erfc", FM_ERFC},
        {"atan2", FM_ATAN2}, {"pow", FM_POW}, {"hypot", FM_HYPOT},
        {"fmod", FM_FMOD}, {"copysign", FM_COPYSIGN}, {"fmax", FM_FMAX},
        {"fmin", FM_FMIN}, {"fdim", FM_FDIM}, {"remainder", FM_REMAINDER},
        {"nextafter", FM_NEXTAFTER},
        {"__isnanf", FM_ISNANF}, {"__isinff", FM_ISINFF},
        {"__finitef", FM_FINITEF}, {"__signbitf", FM_SIGNBITF},
        {"__isnan", FM_ISNAN}, {"__isinf", FM_ISINF},
        {"__finite", FM_FINITE}, {"__signbit", FM_SIGNBIT},
        {"pthread_mutex_lock", FM_PTHREAD_MUTEX_LOCK},
        {"pthread_mutex_timedlock", FM_PTHREAD_MUTEX_LOCK},
        {"pthread_mutex_trylock", FM_PTHREAD_MUTEX_TRYLOCK},
        {"pthread_mutex_unlock", FM_PTHREAD_MUTEX_UNLOCK},
        {"pthread_mutex_init", FM_PTHREAD_MUTEX_INIT},
    };
    for (const auto& e : kEntries) {
        if (std::strcmp(e.name, n) == 0) return e.id;
    }
    return FM_NONE;
}

inline float fast_get_s(AjitEngine* e, size_t idx) {
    auto v = e->jit->GetVector(idx);
    uint32_t b = static_cast<uint32_t>(v[0]);
    float f;
    std::memcpy(&f, &b, sizeof(f));
    return f;
}
inline void fast_set_s(AjitEngine* e, float f) {
    uint32_t b;
    std::memcpy(&b, &f, sizeof(b));
    auto v = e->jit->GetVector(0);
    v[0] = (v[0] & 0xFFFFFFFF00000000ULL) | b;
    e->jit->SetVector(0, v);
}
inline double fast_get_d(AjitEngine* e, size_t idx) {
    auto v = e->jit->GetVector(idx);
    double d;
    std::memcpy(&d, &v[0], sizeof(d));
    return d;
}
inline void fast_set_d(AjitEngine* e, double d) {
    auto v = e->jit->GetVector(0);
    std::memcpy(&v[0], &d, sizeof(d));
    e->jit->SetVector(0, v);
}
inline bool fast_store_bytes(uint64_t ptr, const void* src, size_t n) {
    if (!ptr || !range_has_prot(ptr, n, UC_PROT_WRITE)) return false;
    std::memcpy(g_arena + ptr, src, n);
    return true;
}

// Execute a registered fast native import. Returns false if the operation
// must fall back to the Python handler (e.g. invalid output pointer).
bool run_fast_import(AjitEngine* e, int id) {
    using std::acos; using std::asin; using std::atan; using std::sin; using std::cos;
    using std::tan; using std::sinh; using std::cosh; using std::tanh; using std::asinh;
    using std::acosh; using std::atanh; using std::exp; using std::exp2; using std::expm1;
    using std::log; using std::log2; using std::log10; using std::log1p; using std::sqrt;
    using std::cbrt; using std::fabs; using std::floor; using std::ceil; using std::round;
    using std::trunc; using std::rint; using std::nearbyint; using std::lgamma;
    using std::tgamma; using std::erf; using std::erfc; using std::fmod; using std::pow;
    using std::atan2; using std::hypot; using std::copysign; using std::fmax; using std::fmin;
    using std::fdim; using std::remainder; using std::nextafter;

    if (id == FM_PTHREAD_MUTEX_LOCK || id == FM_PTHREAD_MUTEX_TRYLOCK ||
        id == FM_PTHREAD_MUTEX_UNLOCK || id == FM_PTHREAD_MUTEX_INIT) {
        const uint64_t m = e->jit->GetRegister(0);
        const uint64_t me = e->cur_handle;
        if (id == FM_PTHREAD_MUTEX_INIT) {
            if (m) {
                AcquireSRWLockExclusive(&g_fmutex_mu);
                g_fmutex.erase(m);
                ReleaseSRWLockExclusive(&g_fmutex_mu);
            }
            e->jit->SetRegister(0, 0);
            return true;
        }
        if (id == FM_PTHREAD_MUTEX_UNLOCK) {
            if (m) {
                AcquireSRWLockExclusive(&g_fmutex_mu);
                auto it = g_fmutex.find(m);
                if (it != g_fmutex.end() && it->second.owner == me) {
                    if (it->second.count > 1) {
                        it->second.count--;
                        ReleaseSRWLockExclusive(&g_fmutex_mu);
                        e->jit->SetRegister(0, 0);
                        return true;
                    }
                    if (it->second.waiters == 0) {
                        g_fmutex.erase(it);
                        ReleaseSRWLockExclusive(&g_fmutex_mu);
                        e->jit->SetRegister(0, 0);
                        return true;
                    }
                    ReleaseSRWLockExclusive(&g_fmutex_mu);
                    return false;  // waiters present: Python handoff
                }
                ReleaseSRWLockExclusive(&g_fmutex_mu);
            }
            e->jit->SetRegister(0, 0);
            return true;
        }
        // lock / trylock
        if (m) {
            AcquireSRWLockExclusive(&g_fmutex_mu);
            auto it = g_fmutex.find(m);
            if (it == g_fmutex.end() || it->second.owner == 0) {
                g_fmutex[m] = FastMutexEnt{me, 1, it == g_fmutex.end() ? 0 : it->second.waiters};
                ReleaseSRWLockExclusive(&g_fmutex_mu);
                e->jit->SetRegister(0, 0);
                return true;
            }
            if (it->second.owner == me) {
                it->second.count++;
                ReleaseSRWLockExclusive(&g_fmutex_mu);
                e->jit->SetRegister(0, 0);
                return true;
            }
            ReleaseSRWLockExclusive(&g_fmutex_mu);
            if (id == FM_PTHREAD_MUTEX_TRYLOCK) {
                e->jit->SetRegister(0, 16);  // EBUSY
                return true;
            }
            return false;  // contended lock: Python scheduler blocks/yields
        }
        e->jit->SetRegister(0, 0);
        return true;
    }
    // Float unary: double math then cast to float, matching Python int/float path.
    switch (id) {
        case FM_ACOSF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(acos(static_cast<double>(a)))); return true; }
        case FM_ASINF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(asin(static_cast<double>(a)))); return true; }
        case FM_ATANF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(atan(static_cast<double>(a)))); return true; }
        case FM_SINF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(sin(static_cast<double>(a)))); return true; }
        case FM_COSF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(cos(static_cast<double>(a)))); return true; }
        case FM_TANF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(tan(static_cast<double>(a)))); return true; }
        case FM_SINHF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(sinh(static_cast<double>(a)))); return true; }
        case FM_COSHF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(cosh(static_cast<double>(a)))); return true; }
        case FM_TANHF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(tanh(static_cast<double>(a)))); return true; }
        case FM_ASINHF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(asinh(static_cast<double>(a)))); return true; }
        case FM_ACOSHF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(acosh(static_cast<double>(a)))); return true; }
        case FM_ATANHF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(atanh(static_cast<double>(a)))); return true; }
        case FM_EXPF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(exp(static_cast<double>(a)))); return true; }
        case FM_EXP2F: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(exp2(static_cast<double>(a)))); return true; }
        case FM_EXPM1F: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(expm1(static_cast<double>(a)))); return true; }
        case FM_LOGF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(log(static_cast<double>(a)))); return true; }
        case FM_LOG2F: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(log2(static_cast<double>(a)))); return true; }
        case FM_LOG10F: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(log10(static_cast<double>(a)))); return true; }
        case FM_LOG1PF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(log1p(static_cast<double>(a)))); return true; }
        case FM_SQRTF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(sqrt(static_cast<double>(a)))); return true; }
        case FM_CBRTF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(copysign(pow(fabs(static_cast<double>(a)), 1.0 / 3.0), static_cast<double>(a)))); return true; }
        case FM_FABSF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(fabs(static_cast<double>(a)))); return true; }
        case FM_FLOORF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(floor(static_cast<double>(a)))); return true; }
        case FM_CEILF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(ceil(static_cast<double>(a)))); return true; }
        case FM_ROUNDF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(round(static_cast<double>(a)))); return true; }
        case FM_TRUNCF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(trunc(static_cast<double>(a)))); return true; }
        case FM_RINTF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(rint(static_cast<double>(a)))); return true; }
        case FM_NEARBYINTF: { float a = fast_get_s(e, 0); fast_set_s(e, static_cast<float>(nearbyint(static_cast<double>(a)))); return true; }
        case FM_LGAMMAF: { fast_set_s(e, 0.0f); return true; }
        case FM_TGAMMAF: { fast_set_s(e, 0.0f); return true; }
        case FM_ERFF: { fast_set_s(e, 0.0f); return true; }
        case FM_ERFCF: { fast_set_s(e, 0.0f); return true; }
        case FM_FMODF: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, static_cast<float>(fmod(static_cast<double>(a), static_cast<double>(b)))); return true; }
        case FM_POWF: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, static_cast<float>(pow(static_cast<double>(a), static_cast<double>(b)))); return true; }
        case FM_ATAN2F: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, static_cast<float>(atan2(static_cast<double>(a), static_cast<double>(b)))); return true; }
        case FM_HYPOTF: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, static_cast<float>(hypot(static_cast<double>(a), static_cast<double>(b)))); return true; }
        case FM_COPYSIGNF: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, static_cast<float>(copysign(static_cast<double>(a), static_cast<double>(b)))); return true; }
        case FM_FMAXF: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, a >= b ? a : b); return true; }
        case FM_FMINF: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, a <= b ? a : b); return true; }
        case FM_FDIMF: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, a > b ? static_cast<float>(a - b) : 0.0f); return true; }
        case FM_REMAINDERF: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, static_cast<float>(remainder(static_cast<double>(a), static_cast<double>(b)))); return true; }
        case FM_NEXTAFTERF: { float a = fast_get_s(e, 0), b = fast_get_s(e, 1); fast_set_s(e, static_cast<float>(nextafter(static_cast<double>(a), static_cast<double>(b)))); return true; }
        case FM_LROUNDF: case FM_LLROUNDF: case FM_LRINTF: case FM_LLRINTF: {
            float a = fast_get_s(e, 0);
            long long v = 0;
            if (std::isfinite(a)) {
                if (id == FM_LROUNDF || id == FM_LLROUNDF)
                    v = static_cast<long long>(std::floor(static_cast<double>(a) + 0.5));
                else
                    v = static_cast<long long>(std::llrint(static_cast<double>(a)));
                if (id == FM_LROUNDF || id == FM_LLROUNDF) {
                    if (a < 0.0f) v = static_cast<long long>(std::ceil(static_cast<double>(a) - 0.5));
                }
            }
            e->jit->SetRegister(0, static_cast<uint64_t>(v));
            return true;
        }
        case FM_LROUND: case FM_LLROUND: case FM_LRINT: case FM_LLRINT: {
            double a = fast_get_d(e, 0);
            long long v = 0;
            if (std::isfinite(a)) {
                if (id == FM_LROUND || id == FM_LLROUND) {
                    v = a >= 0.0 ? static_cast<long long>(std::floor(a + 0.5))
                                 : static_cast<long long>(std::ceil(a - 0.5));
                } else {
                    v = static_cast<long long>(std::llrint(a));
                }
            }
            e->jit->SetRegister(0, static_cast<uint64_t>(v));
            return true;
        }
        case FM_FREXPF: case FM_FREXP: {
            bool dbl = (id == FM_FREXP);
            int ex = 0;
            double v = dbl ? fast_get_d(e, 0) : static_cast<double>(fast_get_s(e, 0));
            double m = std::frexp(v, &ex);
            uint64_t ptr = e->jit->GetRegister(0);
            if (ptr && !fast_store_bytes(ptr, &ex, sizeof(int))) return false;
            if (dbl) fast_set_d(e, m); else fast_set_s(e, static_cast<float>(m));
            e->jit->SetRegister(0, 0);
            return true;
        }
        case FM_LDEXPF: case FM_LDEXP: case FM_SCALBNF: case FM_SCALBN: {
            bool dbl = (id == FM_LDEXP || id == FM_SCALBN);
            int ex = static_cast<int>(static_cast<int32_t>(e->jit->GetRegister(0) & 0xFFFFFFFFu));
            double v = dbl ? fast_get_d(e, 0) : static_cast<double>(fast_get_s(e, 0));
            double r = std::ldexp(v, ex);
            if (dbl) fast_set_d(e, r); else fast_set_s(e, static_cast<float>(r));
            return true;
        }
        case FM_SINCOSF: {
            double v = static_cast<double>(fast_get_s(e, 0));
            float sv = static_cast<float>(sin(v)), cv = static_cast<float>(cos(v));
            uint64_t psin = e->jit->GetRegister(0);
            uint64_t pcos = e->jit->GetRegister(1);
            if (psin && !fast_store_bytes(psin, &sv, 4)) return false;
            if (pcos && !fast_store_bytes(pcos, &cv, 4)) return false;
            e->jit->SetRegister(0, 0);
            return true;
        }
        case FM_SINCOS: {
            double v = fast_get_d(e, 0);
            double sv = sin(v), cv = cos(v);
            uint64_t psin = e->jit->GetRegister(0);
            uint64_t pcos = e->jit->GetRegister(1);
            if (psin && !fast_store_bytes(psin, &sv, 8)) return false;
            if (pcos && !fast_store_bytes(pcos, &cv, 8)) return false;
            e->jit->SetRegister(0, 0);
            return true;
        }
        // Double unary
        case FM_SIN: { fast_set_d(e, sin(fast_get_d(e, 0))); return true; }
        case FM_COS: { fast_set_d(e, cos(fast_get_d(e, 0))); return true; }
        case FM_TAN: { fast_set_d(e, tan(fast_get_d(e, 0))); return true; }
        case FM_ASIN: { fast_set_d(e, asin(fast_get_d(e, 0))); return true; }
        case FM_ACOS: { fast_set_d(e, acos(fast_get_d(e, 0))); return true; }
        case FM_ATAN: { fast_set_d(e, atan(fast_get_d(e, 0))); return true; }
        case FM_SINH: { fast_set_d(e, sinh(fast_get_d(e, 0))); return true; }
        case FM_COSH: { fast_set_d(e, cosh(fast_get_d(e, 0))); return true; }
        case FM_TANH: { fast_set_d(e, tanh(fast_get_d(e, 0))); return true; }
        case FM_ASINH: { fast_set_d(e, asinh(fast_get_d(e, 0))); return true; }
        case FM_ACOSH: { fast_set_d(e, acosh(fast_get_d(e, 0))); return true; }
        case FM_ATANH: { fast_set_d(e, atanh(fast_get_d(e, 0))); return true; }
        case FM_EXP: { fast_set_d(e, exp(fast_get_d(e, 0))); return true; }
        case FM_EXP2: { fast_set_d(e, exp2(fast_get_d(e, 0))); return true; }
        case FM_EXPM1: { fast_set_d(e, expm1(fast_get_d(e, 0))); return true; }
        case FM_LOG: { fast_set_d(e, log(fast_get_d(e, 0))); return true; }
        case FM_LOG2: { fast_set_d(e, log2(fast_get_d(e, 0))); return true; }
        case FM_LOG10: { fast_set_d(e, log10(fast_get_d(e, 0))); return true; }
        case FM_LOG1P: { fast_set_d(e, log1p(fast_get_d(e, 0))); return true; }
        case FM_SQRT: { fast_set_d(e, sqrt(fast_get_d(e, 0))); return true; }
        case FM_CBRT: { fast_set_d(e, cbrt(fast_get_d(e, 0))); return true; }
        case FM_FABS: { fast_set_d(e, fabs(fast_get_d(e, 0))); return true; }
        case FM_FLOOR: { fast_set_d(e, floor(fast_get_d(e, 0))); return true; }
        case FM_CEIL: { fast_set_d(e, ceil(fast_get_d(e, 0))); return true; }
        case FM_ROUND: { fast_set_d(e, round(fast_get_d(e, 0))); return true; }
        case FM_TRUNC: { fast_set_d(e, trunc(fast_get_d(e, 0))); return true; }
        case FM_RINT: { fast_set_d(e, rint(fast_get_d(e, 0))); return true; }
        case FM_NEARBYINT: { fast_set_d(e, nearbyint(fast_get_d(e, 0))); return true; }
        case FM_LGAMMA: case FM_TGAMMA: case FM_ERF: case FM_ERFC: { fast_set_d(e, 0.0); return true; }
        // Double binary
        case FM_ATAN2: { fast_set_d(e, atan2(fast_get_d(e, 0), fast_get_d(e, 1))); return true; }
        case FM_POW: { fast_set_d(e, pow(fast_get_d(e, 0), fast_get_d(e, 1))); return true; }
        case FM_HYPOT: { fast_set_d(e, hypot(fast_get_d(e, 0), fast_get_d(e, 1))); return true; }
        case FM_FMOD: { fast_set_d(e, fmod(fast_get_d(e, 0), fast_get_d(e, 1))); return true; }
        case FM_COPYSIGN: { fast_set_d(e, copysign(fast_get_d(e, 0), fast_get_d(e, 1))); return true; }
        case FM_FMAX: { double a = fast_get_d(e, 0), b = fast_get_d(e, 1); fast_set_d(e, a >= b ? a : b); return true; }
        case FM_FMIN: { double a = fast_get_d(e, 0), b = fast_get_d(e, 1); fast_set_d(e, a <= b ? a : b); return true; }
        case FM_FDIM: { double a = fast_get_d(e, 0), b = fast_get_d(e, 1); fast_set_d(e, a > b ? a - b : 0.0); return true; }
        case FM_REMAINDER: { fast_set_d(e, remainder(fast_get_d(e, 0), fast_get_d(e, 1))); return true; }
        case FM_NEXTAFTER: { fast_set_d(e, nextafter(fast_get_d(e, 0), fast_get_d(e, 1))); return true; }
        case FM_ISNANF: case FM_ISINFF: case FM_FINITEF: case FM_SIGNBITF: {
            float a = fast_get_s(e, 0);
            int r = 0;
            if (id == FM_ISNANF) r = std::isnan(a) ? 1 : 0;
            else if (id == FM_ISINFF) r = std::isinf(a) ? 1 : 0;
            else if (id == FM_FINITEF) r = std::isfinite(a) ? 1 : 0;
            else r = std::signbit(a) ? 1 : 0;
            e->jit->SetRegister(0, static_cast<uint64_t>(r));
            return true;
        }
        case FM_ISNAN: case FM_ISINF: case FM_FINITE: case FM_SIGNBIT: {
            double a = fast_get_d(e, 0);
            int r = 0;
            if (id == FM_ISNAN) r = std::isnan(a) ? 1 : 0;
            else if (id == FM_ISINF) r = std::isinf(a) ? 1 : 0;
            else if (id == FM_FINITE) r = std::isfinite(a) ? 1 : 0;
            else r = std::signbit(a) ? 1 : 0;
            e->jit->SetRegister(0, static_cast<uint64_t>(r));
            return true;
        }
        default:
            return false;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Exported C ABI
// ---------------------------------------------------------------------------
extern "C" {

__declspec(dllexport) uint64_t ajit_arena_base(void) {
    return reinterpret_cast<uint64_t>(g_arena);
}

__declspec(dllexport) void* ajit_create(int requested_proc_id, uint64_t cycle_chunk) {
    {
        std::lock_guard<std::mutex> lk(g_init_mu);
        init_arena_once_locked();
    }
    bool is_auto = false;
    int pid = -1;
    if (requested_proc_id >= 0 && requested_proc_id < 256) {
        std::lock_guard<std::mutex> lk(g_proc_mu);
        if (!g_proc_used[requested_proc_id]) {
            g_proc_used[requested_proc_id] = true;
            pid = requested_proc_id;
        }
    }
    if (pid < 0) pid = allocate_proc_id(is_auto);
    if (pid < 0) pid = 0;

    auto* e = new AjitEngine(pid);
    e->auto_proc = is_auto || (requested_proc_id < 0);
    if (cycle_chunk > 0) e->cycle_chunk = cycle_chunk;
    e->make_jits();
    {
        std::lock_guard<std::mutex> lk(g_engines_mu);
        g_engines.push_back(e);
    }
    return static_cast<void*>(e);
}

__declspec(dllexport) void ajit_destroy(void* handle) {
    auto* e = static_cast<AjitEngine*>(handle);
    if (!e) return;
    {
        std::lock_guard<std::mutex> lk(g_engines_mu);
        auto it = std::find(g_engines.begin(), g_engines.end(), e);
        if (it != g_engines.end()) g_engines.erase(it);
    }
    if (e->processor_id >= 0 && e->processor_id < 256) {
        std::lock_guard<std::mutex> lk(g_proc_mu);
        g_proc_used[e->processor_id] = false;
    }
    delete e;
}

__declspec(dllexport) int ajit_mem_map(void* /*ctx*/, uint64_t addr, uint64_t size, uint32_t prot) {
    if (size == 0) return 0;
    uint64_t lo = addr & ~(PAGE_SZ - 1);
    uint64_t hi = (addr + size + PAGE_SZ - 1) & ~(PAGE_SZ - 1);
    if (hi > ARENA_SIZE || hi <= lo) return 0;
    // Commit (or ensure committed) host pages. On Windows MEM_COMMIT on already
    // committed pages succeeds. Physical RAM is allocated lazily on first touch.
    void* r = VirtualAlloc(g_arena + lo, hi - lo, MEM_COMMIT, PAGE_READWRITE);
    if (!r) return 0;
    for (uint64_t p = lo >> 12; p < (hi >> 12); ++p) {
        g_page_prot[p].store(static_cast<uint8_t>(prot & 7), std::memory_order_relaxed);
    }
    return 1;
}

__declspec(dllexport) int ajit_mem_unmap(void* /*ctx*/, uint64_t addr, uint64_t size) {
    uint64_t lo = addr & ~(PAGE_SZ - 1);
    uint64_t hi = (addr + size + PAGE_SZ - 1) & ~(PAGE_SZ - 1);
    if (hi > ARENA_SIZE || hi <= lo) return 0;
    VirtualFree(g_arena + lo, hi - lo, MEM_DECOMMIT);
    for (uint64_t p = lo >> 12; p < (hi >> 12); ++p) {
        g_page_prot[p].store(0, std::memory_order_relaxed);
    }
    // Invalidate translated code overlapping unmapped pages
    std::lock_guard<std::mutex> lk(g_engines_mu);
    for (AjitEngine* e : g_engines) {
        e->jit->InvalidateCacheRange(lo, static_cast<size_t>(hi - lo));
        e->fb_jit->InvalidateCacheRange(lo, static_cast<size_t>(hi - lo));
    }
    return 1;
}

__declspec(dllexport) int ajit_mem_protect(void* /*ctx*/, uint64_t addr, uint64_t size, uint32_t prot) {
    uint64_t lo = addr & ~(PAGE_SZ - 1);
    uint64_t hi = (addr + size + PAGE_SZ - 1) & ~(PAGE_SZ - 1);
    if (hi > ARENA_SIZE || hi <= lo) return 0;
    for (uint64_t p = lo >> 12; p < (hi >> 12); ++p) {
        g_page_prot[p].store(static_cast<uint8_t>(prot & 7), std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lk(g_engines_mu);
    for (AjitEngine* e : g_engines) {
        e->jit->InvalidateCacheRange(lo, static_cast<size_t>(hi - lo));
        e->fb_jit->InvalidateCacheRange(lo, static_cast<size_t>(hi - lo));
    }
    return 1;
}

// Query contiguous run of pages with same protection; returns length of run (>=1)
// and writes prot, or 0 if page at addr is unmapped.
__declspec(dllexport) uint64_t ajit_mem_query_page(void* /*ctx*/, uint64_t addr, uint32_t* out_prot) {
    if (addr >= ARENA_SIZE) return 0;
    uint8_t p0 = g_page_prot[addr >> 12].load(std::memory_order_relaxed);
    if (out_prot) *out_prot = p0;
    if (p0 == 0) return 0;
    uint64_t pg = (addr >> 12) + 1;
    while (pg < NUM_PAGES && g_page_prot[pg].load(std::memory_order_relaxed) == p0) ++pg;
    return (pg << 12) - addr;
}

__declspec(dllexport) int ajit_mem_read(void* /*ctx*/, uint64_t addr, void* dst, uint64_t size) {
    if (size == 0) return 1;
    if (!range_has_prot(addr, size, UC_PROT_READ)) return 0;
    std::memcpy(dst, g_arena + addr, static_cast<size_t>(size));
    return 1;
}

__declspec(dllexport) uint64_t ajit_mem_read_u32(void* /*ctx*/, uint64_t addr, uint32_t* ok) {
    uint32_t v = 0;
    if (range_has_prot(addr, 4, UC_PROT_READ)) {
        std::memcpy(&v, g_arena + addr, 4);
        if (ok) *ok = 1;
    } else if (ok) {
        *ok = 0;
    }
    return v;
}

__declspec(dllexport) uint64_t ajit_mem_read_u64(void* /*ctx*/, uint64_t addr, uint32_t* ok) {
    uint64_t v = 0;
    if (range_has_prot(addr, 8, UC_PROT_READ)) {
        std::memcpy(&v, g_arena + addr, 8);
        if (ok) *ok = 1;
    } else if (ok) {
        *ok = 0;
    }
    return v;
}

__declspec(dllexport) int ajit_mem_write(void* ctx, uint64_t addr, const void* src, uint64_t size) {
    if (size == 0) return 1;
    if (!range_has_prot(addr, size, UC_PROT_WRITE)) return 0;
    std::memcpy(g_arena + addr, src, static_cast<size_t>(size));
    if (range_has_exec(addr, size)) {
        auto* e = static_cast<AjitEngine*>(ctx);
        if (e) {
            e->jit->InvalidateCacheRange(addr, static_cast<size_t>(size));
            e->fb_jit->InvalidateCacheRange(addr, static_cast<size_t>(size));
        }
    }
    return 1;
}

__declspec(dllexport) int ajit_mem_write_u32(void* ctx, uint64_t addr, uint32_t value) {
    if (!range_has_prot(addr, 4, UC_PROT_WRITE)) return 0;
    std::memcpy(g_arena + addr, &value, 4);
    if (range_has_exec(addr, 4) && ctx) {
        auto* e = static_cast<AjitEngine*>(ctx);
        e->jit->InvalidateCacheRange(addr, 4);
        e->fb_jit->InvalidateCacheRange(addr, 4);
    }
    return 1;
}

__declspec(dllexport) int ajit_mem_write_u64(void* ctx, uint64_t addr, uint64_t value) {
    if (!range_has_prot(addr, 8, UC_PROT_WRITE)) return 0;
    std::memcpy(g_arena + addr, &value, 8);
    if (range_has_exec(addr, 8) && ctx) {
        auto* e = static_cast<AjitEngine*>(ctx);
        e->jit->InvalidateCacheRange(addr, 8);
        e->fb_jit->InvalidateCacheRange(addr, 8);
    }
    return 1;
}

__declspec(dllexport) void ajit_get_state(void* handle, AjitCpuState* out) {
    get_state_impl(static_cast<AjitEngine*>(handle), out);
}

__declspec(dllexport) void ajit_set_state(void* handle, const AjitCpuState* in) {
    set_state_impl(static_cast<AjitEngine*>(handle), in);
}

__declspec(dllexport) void ajit_reg_write_raw(void* handle, uint64_t pc, uint64_t lr, uint64_t sp) {
    auto* e = static_cast<AjitEngine*>(handle);
    e->jit->SetPC(pc);
    e->jit->SetRegister(30, lr);
    e->jit->SetSP(sp);
}

__declspec(dllexport) void ajit_set_thunk_range(void* handle, uint64_t base, uint64_t size) {
    auto* e = static_cast<AjitEngine*>(handle);
    e->thunk_base = base;
    e->thunk_size = size;
}

__declspec(dllexport) void ajit_fastheap_config(void* handle, uint64_t base, uint64_t size,
                                               const uint64_t* thunk_vas) {
    auto* e = static_cast<AjitEngine*>(handle);
    if (!thunk_vas || !thunk_vas[0] || base == 0 || size == 0) return;
    std::lock_guard<std::mutex> lk(g_fh.mu);
    for (int i = 0; i < 5; ++i) e->fh_thunks[i] = thunk_vas[i];
    g_fh.base = base;
    g_fh.size = size;
    g_fh.bump_rel = 0;
    g_fh.committed = 0;
    g_fh.free_addr.clear();
    g_fh.free_sz.clear();
    g_fh.enabled = true;
}

__declspec(dllexport) void ajit_fastheap_stats(void* /*handle*/, uint64_t* out, int n) {
    if (!out || n < 9) return;
    std::lock_guard<std::mutex> lk(g_fh.mu);
    out[0] = g_fh.enabled ? 1 : 0;
    out[1] = g_fh.bump_rel;
    out[2] = g_fh.committed;
    out[3] = g_fh.n_malloc;
    out[4] = g_fh.n_free;
    out[5] = g_fh.n_realloc;
    out[6] = g_fh.n_fallback;
    out[7] = g_fh.n_live;
    out[8] = g_fh.peak_live;  // bytes
    if (n >= 10) out[9] = g_fh.bytes_live;
}

// Helpers for the Python heap fallback path (fast heap exhausted, or a Python
// bump-heap overflow). All take the same g_fh.mu lock as the BRK handler.

__declspec(dllexport) uint64_t ajit_fastheap_usable_size(void* /*handle*/, uint64_t ptr) {
    std::lock_guard<std::mutex> lk(g_fh.mu);
    FhHdr h{};
    if (!g_fh.enabled || ptr == 0) return 0;
    if (!fh_hdr_read(ptr, h) || (h.cls_flags & FH_FREE_BIT)) return 0;
    return h.cap;
}

__declspec(dllexport) int ajit_fastheap_free(void* /*handle*/, uint64_t ptr) {
    std::lock_guard<std::mutex> lk(g_fh.mu);
    FhHdr h{};
    if (!g_fh.enabled || ptr == 0) return 0;
    return fh_free_locked(ptr, h) ? 1 : 0;
}

__declspec(dllexport) uint64_t ajit_fastheap_malloc(void* /*handle*/, uint64_t size) {
    std::lock_guard<std::mutex> lk(g_fh.mu);
    if (!g_fh.enabled) return 0;
    const uint64_t p = fh_malloc_locked(size);
    if (p) g_fh.n_malloc++;
    return p;
}

__declspec(dllexport) void ajit_set_sentinel_range(void* handle, uint64_t base, uint64_t size, int fill_brk) {
    auto* e = static_cast<AjitEngine*>(handle);
    e->sentinel_base = base;
    e->sentinel_size = size;
    e->fill_sentinel_brk = (fill_brk != 0);
}

__declspec(dllexport) void ajit_set_callbacks(void* handle, uint64_t user,
                                             CodeCbFn code_cb, IntrCbFn intr_cb,
                                             InsnCbFn insn_cb, MemCbFn mem_cb) {
    auto* e = static_cast<AjitEngine*>(handle);
    e->cb_user = user;
    e->code_cb = code_cb;
    e->intr_cb = intr_cb;
    e->insn_cb = insn_cb;
    e->mem_cb = mem_cb;
}

// Register hot imported thunks handled natively in C++ (no Python callback).
// Must be called while the engine is not executing (safe at startup).
__declspec(dllexport) void ajit_set_fast_thunks(void* handle, const uint64_t* thunk_vas,
                                                const char* const* names, size_t count) {
    auto* e = static_cast<AjitEngine*>(handle);
    if (!e || !thunk_vas || !names) return;
    e->fast_thunks.clear();
    for (size_t i = 0; i < count; ++i) {
        FastMathId id = names[i] ? fast_math_id(names[i]) : FM_NONE;
        if (id != FM_NONE && thunk_vas[i]) {
            e->fast_thunks.emplace(thunk_vas[i], static_cast<int>(id));
        }
    }
}

__declspec(dllexport) void ajit_set_vk_dispatch(void* handle, void* fn_dispatch,
                                                void* fn_dispatch_args,
                                                const uint64_t* thunk_vas,
                                                const char* const* names, size_t count) {
    g_vk_dispatch.store(reinterpret_cast<VkDispatchFn>(fn_dispatch), std::memory_order_release);
    g_vk_dispatch_args.store(reinterpret_cast<VkDispatchArgsFn>(fn_dispatch_args),
                             std::memory_order_release);
    auto* e = static_cast<AjitEngine*>(handle);
    if (!e || !thunk_vas || !names) return;
    e->vk_thunks.clear();
    for (size_t i = 0; i < count; ++i) {
        if (thunk_vas[i] && names[i]) e->vk_thunks.emplace(thunk_vas[i], std::string(names[i]));
    }
}

__declspec(dllexport) void ajit_set_cur_handle(void* handle, uint64_t h) {
    if (auto* e = static_cast<AjitEngine*>(handle)) e->cur_handle = h;
}

// Python <-> fast mutex table sync. waiters is the number of cooperative
// waiters blocked on the mutex; when non-zero, release falls back to Python so
// the scheduler handoff can transfer ownership.
__declspec(dllexport) int ajit_mutex_get(void* /*handle*/, uint64_t m,
                                         uint64_t* owner, uint32_t* count, uint32_t* waiters) {
    AcquireSRWLockShared(&g_fmutex_mu);
    auto it = g_fmutex.find(m);
    int found = it != g_fmutex.end() ? 1 : 0;
    if (found) {
        if (owner) *owner = it->second.owner;
        if (count) *count = it->second.count;
        if (waiters) *waiters = it->second.waiters;
    }
    ReleaseSRWLockShared(&g_fmutex_mu);
    return found;
}

__declspec(dllexport) void ajit_mutex_set(void* /*handle*/, uint64_t m, uint64_t owner,
                                          uint32_t count, uint32_t waiters) {
    AcquireSRWLockExclusive(&g_fmutex_mu);
    if (owner == 0) {
        if (waiters == 0) g_fmutex.erase(m);
        else g_fmutex[m] = FastMutexEnt{0, 0, waiters};
    } else {
        g_fmutex[m] = FastMutexEnt{owner, count ? count : 1, waiters};
    }
    ReleaseSRWLockExclusive(&g_fmutex_mu);
}

__declspec(dllexport) void ajit_mutex_set_waiters(void* /*handle*/, uint64_t m, uint32_t waiters) {
    AcquireSRWLockExclusive(&g_fmutex_mu);
    if (waiters == 0) {
        auto it = g_fmutex.find(m);
        if (it != g_fmutex.end()) {
            it->second.waiters = 0;
            if (it->second.owner == 0) g_fmutex.erase(it);
        }
    } else {
        auto& ent = g_fmutex[m];
        ent.waiters = waiters;
    }
    ReleaseSRWLockExclusive(&g_fmutex_mu);
}

__declspec(dllexport) int ajit_take_coop_yield(void* handle) {
    auto* e = static_cast<AjitEngine*>(handle);
    if (!e) return 0;
    const bool y = e->coop_yielded;
    e->coop_yielded = false;
    return y ? 1 : 0;
}

// pairs: flat array of (begin, end_inclusive) uint64_t pairs for soft code hooks
// (excludes the thunk range). Rebuilds set and clears JIT code cache so changed
// addresses retranslate.
__declspec(dllexport) void ajit_set_code_hooks(void* handle, const uint64_t* pairs, size_t count) {
    auto* e = static_cast<AjitEngine*>(handle);
    {
        std::unique_lock<std::shared_mutex> lk(e->soft_mu);
        e->soft_points.clear();
        e->soft_ranges.clear();
        e->soft_n = 0;
        for (size_t i = 0; i < count; ++i) {
            uint64_t b = pairs[2 * i], en = pairs[2 * i + 1];
            if (e->thunk_size && b >= e->thunk_base && b < e->thunk_base + e->thunk_size) continue;
            if (b == en) {
                e->soft_points.insert(b);
            } else if (e->soft_n < 64) {
                size_t idx = e->soft_n++;
                e->soft_lo[idx] = b;
                e->soft_hi[idx] = en;
                e->soft_ranges.emplace_back(b, en);
            }
        }
    }
    // ClearCache halts running Jit if executing (only call when not executing,
    // or it will safely apply on next Run()). Halt bits are cleared before Run.
    e->jit->ClearCache();
    e->fb_jit->ClearCache();
    e->clear_halt_clean(e->jit.get());
    e->clear_halt_clean(e->fb_jit.get());
}

__declspec(dllexport) void ajit_invalidate_cache(void* handle, uint64_t start, uint64_t size) {
    auto* e = static_cast<AjitEngine*>(handle);
    if (size == 0) return;
    e->jit->InvalidateCacheRange(start, static_cast<size_t>(size));
    e->fb_jit->InvalidateCacheRange(start, static_cast<size_t>(size));
}

__declspec(dllexport) void ajit_clear_cache(void* handle) {
    auto* e = static_cast<AjitEngine*>(handle);
    e->jit->ClearCache();
    e->fb_jit->ClearCache();
    e->clear_halt_clean(e->jit.get());
    e->clear_halt_clean(e->fb_jit.get());
}

__declspec(dllexport) void ajit_emu_stop(void* handle) {
    auto* e = static_cast<AjitEngine*>(handle);
    e->stop_flag.store(true, std::memory_order_release);
    e->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
}

// Returns status: 0 = normal stop (until reached / emu_stop / timeout), 1 = fault/error
__declspec(dllexport) int ajit_emu_start(void* handle, uint64_t begin, uint64_t until,
                                        uint64_t timeout_us, double* out_guest_ms,
                                        double* out_sync_ms) {
    auto* e = static_cast<AjitEngine*>(handle);
    e->stop_flag.store(false, std::memory_order_release);
    e->coop_yielded = false;
    CbState& ms = e->main_cbs.st;
    ms.interp_pending = false;
    ms.fault_pending = false;
    ms.trap_kind = 0;

    e->clear_halt_clean(e->jit.get());
    e->jit->SetPC(begin);
    // Dynarmic expects starting PC set; ClearExclusiveState avoids stale reservations
    e->jit->ClearExclusiveState();

    const uint64_t start_us = steady_us_now();
    const uint64_t end_us = timeout_us ? start_us + timeout_us : 0;

    uint64_t guest_ns = 0;
    uint64_t sync_ns = 0;
    int status = 0;
    int spin_cycles_accum = 0;

    while (true) {
        if (e->stop_flag.load(std::memory_order_acquire)) {
            status = 0;
            break;
        }
        uint64_t pc = e->jit->GetPC();
        if (pc == until) {
            status = 0;
            break;
        }
        if (end_us) {
            uint64_t now_us = steady_us_now();
            if (now_us >= end_us) {
                status = 0;
                break;
            }
        }
        if (e->is_sentinel_addr(pc)) {
            // Reached sentinel even without fetching (e.g. indirect branch PC set)
            status = 0;
            break;
        }

        e->clear_halt_clean(e->jit.get());
        const auto r0 = Clock::now();
        run_main_jit_seh(e->jit.get(), ms);
        const auto r1 = Clock::now();
        guest_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(r1 - r0).count());

        // 1) Interpreter fallback requested (state already flushed to JitState)
        if (ms.interp_pending) {
            uint64_t ipc = ms.interp_pc;
            size_t cnt = ms.interp_count;
            ms.interp_pending = false;
            if (!e->run_interp_batch(ipc, cnt)) {
                // fault_pending is set in ms below
            }
            continue;
        }

        // 2) Unmapped / protection memory fault
        if (ms.fault_pending) {
            // EmitCheckMemoryAbort writes exact faulting instruction PC into jit_state.pc;
            // NoExecuteFault also calls SetPC(pc) before halting.
            uint64_t fpc = e->jit->GetPC();
            ms.fault_pc = fpc;
            e->jit->SetPC(fpc);
            if (e->mem_cb) {
                e->mem_cb(e->cb_user, ms.fault_access, ms.fault_addr, ms.fault_size, ms.fault_value);
            }
            ms.fault_pending = false;
            if (e->stop_flag.load(std::memory_order_acquire)) {
                status = 0;
            } else {
                status = 1;
            }
            break;
        }

        // 3) BRK / SVC / Invalid instruction traps
        if (ms.trap_kind != 0) {
            const int tk = ms.trap_kind;
            const uint64_t tpc = ms.trap_pc;
            static const bool dbg = GetEnvironmentVariableA("PB_JIT_DEBUG", nullptr, 0) > 0;
            if (dbg) {
                fprintf(stderr, "[ajit] trap tk=%d tpc=0x%llx jit_pc=0x%llx sb=0x%llx ss=0x%llx\n",
                        tk, (unsigned long long)tpc, (unsigned long long)e->jit->GetPC(),
                        (unsigned long long)e->sentinel_base, (unsigned long long)e->sentinel_size);
            }
            ms.trap_kind = 0;
            e->jit->SetPC(tpc);
            e->jit->ClearExclusiveState();

            if (tk == static_cast<int>(TrapKind::Brk)) {
                if (e->is_sentinel_addr(tpc)) {
                    e->jit->SetPC(tpc);
                    status = 0;
                    break;
                }
                const bool is_thunk = e->is_thunk_addr(tpc);
                const bool is_hook = !is_thunk && e->is_soft_hook_addr(tpc);
                if (is_thunk && !is_hook) {
                    // Native Vulkan bridge dispatch: vk* calls run entirely in C++.
                    auto vit = e->vk_thunks.find(tpc);
                    if (vit != e->vk_thunks.end()) {
                        VkDispatchArgsFn fda = g_vk_dispatch_args.load(std::memory_order_acquire);
                        VkDispatchFn fd = g_vk_dispatch.load(std::memory_order_acquire);
                        if (fda || fd) {
                            uint64_t vargs[10];
                            for (int ai = 0; ai < 8; ++ai)
                                vargs[ai] = e->jit->GetRegister(static_cast<size_t>(ai));
                            uint32_t argc = 8;
                            if (vit->second == "vkCmdPipelineBarrier") {
                                argc = 10;
                                const uint64_t sp = e->jit->GetSP();
                                if (range_has_prot(sp, 16, UC_PROT_READ)) {
                                    std::memcpy(&vargs[8], g_arena + sp, 8);
                                    std::memcpy(&vargs[9], g_arena + sp + 8, 8);
                                } else {
                                    vargs[8] = 0;
                                    vargs[9] = 0;
                                }
                            }
                            uint64_t out = 0;
                            int rc;
                            if (fda) {
                                rc = fda(vit->second.c_str(), vargs, argc,
                                         e->jit->GetRegister(30), g_arena, 0, ARENA_SIZE, &out);
                            } else {
                                rc = fd(vit->second.c_str(), vargs, e->jit->GetRegister(30),
                                        g_arena, 0, ARENA_SIZE, &out);
                            }
                            if (rc != 0)
                                e->jit->SetRegister(0, 0xFFFFFFF7ULL);  // VK_ERROR_INITIALIZATION_FAILED
                            else
                                e->jit->SetRegister(0, out & 0xFFFFFFFFULL);
                            e->jit->SetPC(e->jit->GetRegister(30));
                            if (++e->fast_calls >= 8192) {
                                e->fast_calls = 0;
                                e->coop_yielded = true;
                                status = 0;
                                break;
                            }
                            continue;
                        }
                    }
                    // Native fast import (math/libm): no Python round-trip.
                    auto fit = e->fast_thunks.find(tpc);
                    if (fit != e->fast_thunks.end()) {
                        if (run_fast_import(e, fit->second)) {
                            e->jit->SetPC(e->jit->GetRegister(30));
                            if (++e->fast_calls >= 8192) {
                                e->fast_calls = 0;
                                e->coop_yielded = true;
                                status = 0;
                                break;
                            }
                            continue;
                        }
                        e->jit->SetPC(tpc);
                    }
                    const int fh_op = e->fh_op_for_pc(tpc);
                    if (fh_op >= 0) {
                        const uint64_t x0 = e->jit->GetRegister(0);
                        const uint64_t x1 = e->jit->GetRegister(1);
                        bool handled = true;
                        uint64_t ret = 0;
                        {
                            std::lock_guard<std::mutex> lk(g_fh.mu);
                            if (fh_op == 0) {  // malloc
                                ret = fh_malloc_locked(x0);
                                g_fh.n_malloc++;
                                if (!ret) handled = false;
                            } else if (fh_op == 1) {  // free
                                FhHdr h{};
                                if (x0 == 0) {
                                    ret = 0;
                                } else if (fh_free_locked(x0, h)) {
                                    ret = 0;
                                } else if (x0 >= g_fh.base + 16 && x0 - 16 < g_fh.base + g_fh.committed) {
                                    // Fast-heap range pointer (double free / stale): never hand to Python.
                                    ret = 0;
                                } else {
                                    handled = false;  // Python-heap pointer (memalign/posix_memalign/mmap/strdup)
                                }
                            } else if (fh_op == 2) {  // realloc
                                FhHdr h{};
                                g_fh.n_realloc++;
                                if (x0 == 0) {
                                    ret = fh_malloc_locked(x1);
                                    g_fh.n_malloc++;
                                    if (!ret && x1 != 0) handled = false;
                                } else if (x1 == 0) {
                                    if (fh_free_locked(x0, h)) { ret = 0; }
                                    else if (x0 >= g_fh.base + 16 && x0 - 16 < g_fh.base + g_fh.committed) { ret = 0; }
                                    else handled = false;
                                } else if (fh_hdr_read(x0, h) && !(h.cls_flags & FH_FREE_BIT)) {
                                    if (h.cap >= x1) {
                                        ret = x0;
                                    } else {
                                        const uint64_t np = fh_malloc_locked(x1);
                                        if (np) {
                                            const uint64_t cp = h.cap < x1 ? h.cap : x1;
                                            std::memcpy(g_arena + np, g_arena + x0, static_cast<size_t>(cp));
                                            fh_free_locked(x0, h);
                                            ret = np;
                                        } else {
                                            // Fast heap full (transient load peak): hand over to the Python
                                            // heap, which copies from the old block via ajit_fastheap_usable_size.
                                            // Returning NULL here would be a false OOM for the guest.
                                            handled = false;
                                            g_fh.n_fallback++;
                                        }
                                    }
                                } else if (x0 >= g_fh.base + 16 && x0 - 16 < g_fh.base + g_fh.committed) {
                                    ret = 0;  // stale fast-heap pointer: never pass to Python realloc (data loss)
                                } else {
                                    handled = false;  // Python-heap pointer: Python realloc tracks its size
                                }
                            } else if (fh_op == 3) {  // calloc
                                if (x1 != 0 && x0 > UINT64_MAX / x1) {
                                    ret = 0;
                                } else {
                                    const uint64_t total = x0 * x1;
                                    ret = fh_malloc_locked(total);
                                    if (ret) std::memset(g_arena + ret, 0, static_cast<size_t>(total));
                                    else if (total != 0) handled = false;
                                }
                            } else if (fh_op == 4) {  // malloc_usable_size
                                FhHdr h{};
                                if (x0 == 0) ret = 0;
                                else if (fh_hdr_read(x0, h)) ret = h.cap;
                                else handled = false;
                            }
                        }
                        if (handled) {
                            static const bool fh_dbg = (getenv("PB_FAST_HEAP_DEBUG") != nullptr);
                            if (fh_dbg) {
                                fprintf(stderr, "FHDBG op=%d x0=0x%llx x1=0x%llx ret=0x%llx lr=0x%llx\n",
                                        fh_op, (unsigned long long)x0, (unsigned long long)x1,
                                        (unsigned long long)ret, (unsigned long long)e->jit->GetRegister(30));
                            }
                            e->jit->SetRegister(0, ret);
                            e->jit->SetPC(e->jit->GetRegister(30));  // RET X30
                            continue;
                        }
                        std::lock_guard<std::mutex> lk(g_fh.mu);
                        g_fh.n_fallback++;
                    }
                }
                if (is_thunk || is_hook) {
                    if (e->code_cb) e->code_cb(e->cb_user, tpc, 4);
                    if (e->stop_flag.load(std::memory_order_acquire)) {
                        status = 0;
                        break;
                    }
                    if (e->jit->GetPC() == tpc) {
                        if (is_thunk) {
                            // RET_A64: PC = LR (X30)
                            e->jit->SetPC(e->jit->GetRegister(30));
                        } else {
                            // Soft code hook: run original instruction on fallback Jit
                            if (!e->step_one_fallback(tpc)) {
                                continue;  // let loop handle fault/trap now stored in ms
                            }
                        }
                    }
                    continue;
                }
                // Guest's own BRK instruction (assert/abort path) -> deliver INTR
                if (e->intr_cb) e->intr_cb(e->cb_user, 2);
                if (e->stop_flag.load(std::memory_order_acquire)) {
                    status = 0;
                } else {
                    status = 1;
                }
                break;
            }

            if (tk == static_cast<int>(TrapKind::Svc)) {
                if (e->intr_cb) e->intr_cb(e->cb_user, ms.svc_imm ? ms.svc_imm : 2);
                if (e->stop_flag.load(std::memory_order_acquire)) {
                    status = 0;
                    break;
                }
                if (e->jit->GetPC() == tpc) {
                    e->jit->SetPC(tpc + 4);
                }
                continue;
            }

            // InsnInvalid
            if (e->insn_cb) e->insn_cb(e->cb_user, tpc);
            if (e->stop_flag.load(std::memory_order_acquire)) {
                status = 0;
            } else {
                status = 1;
            }
            break;
        }

        // Otherwise Run() returned for cycle budget exhaustion, block linking
        // or cache invalidation. Loop immediately in C++ with zero Python calls.
        // Light cooperative spin/preemption check: every ~64 bursts (~few ms),
        // yield once to Windows scheduler so spinning guest threads don't starve.
        spin_cycles_accum++;
        if ((spin_cycles_accum & 0xFF) == 0) {
            const auto s0 = Clock::now();
            SwitchToThread();
            const auto s1 = Clock::now();
            sync_ns += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(s1 - s0).count());
        }
    }

    e->total_jit_ns.fetch_add(guest_ns, std::memory_order_relaxed);
    g_total_jit_ns.fetch_add(guest_ns, std::memory_order_relaxed);
    g_global_os_wait_ns.fetch_add(sync_ns, std::memory_order_relaxed);

    if (out_guest_ms) *out_guest_ms = static_cast<double>(guest_ns) / 1e6;
    if (out_sync_ms) *out_sync_ms = static_cast<double>(sync_ns) / 1e6;
    return status;
}

// Spin-then-WaitOnAddress gate on guest memory address (uint32_t aligned).
// Spins spin_iters rounds of _mm_pause() while *addr == expected, then blocks in
// OS WaitOnAddress. Returns 1 if value changed from expected, 0 on timeout.
__declspec(dllexport) int ajit_gate_wait(void* handle, uint64_t guest_addr, uint32_t expected,
                                         int spin_iters, uint32_t timeout_ms) {
    if (!range_has_prot(guest_addr, 4, UC_PROT_READ)) return 0;
    auto* p = reinterpret_cast<std::atomic<uint32_t>*>(g_arena + guest_addr);
    for (int i = 0; i < spin_iters; ++i) {
        if (p->load(std::memory_order_acquire) != expected) return 1;
        for (int k = 0; k < 16; ++k) _mm_pause();
    }
    if (p->load(std::memory_order_acquire) != expected) return 1;
    uint32_t cmp = expected;
    const auto t0 = Clock::now();
    BOOL ok = WaitOnAddress(reinterpret_cast<volatile void*>(g_arena + guest_addr),
                            &cmp, sizeof(uint32_t), timeout_ms);
    const auto t1 = Clock::now();
    uint64_t wait_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    g_global_os_wait_ns.fetch_add(wait_ns, std::memory_order_relaxed);
    if (auto* e = static_cast<AjitEngine*>(handle)) {
        // Account OS blocking time as sync, not guest busy time
        (void)e;
    }
    return ok || p->load(std::memory_order_acquire) != expected ? 1 : 0;
}

__declspec(dllexport) void ajit_gate_wake(void* /*handle*/, uint64_t guest_addr, int all) {
    if (guest_addr >= ARENA_SIZE) return;
    if (all) WakeByAddressAll(reinterpret_cast<PVOID>(g_arena + guest_addr));
    else WakeByAddressSingle(reinterpret_cast<PVOID>(g_arena + guest_addr));
}

__declspec(dllexport) void ajit_prof_totals(uint64_t* out_jit_ns, uint64_t* out_os_wait_ns) {
    if (out_jit_ns) *out_jit_ns = g_total_jit_ns.load(std::memory_order_relaxed);
    if (out_os_wait_ns) *out_os_wait_ns = g_global_os_wait_ns.load(std::memory_order_relaxed);
}

}  // extern "C"
