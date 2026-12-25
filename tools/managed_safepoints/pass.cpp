// The ManagedThread profile's safe-point passes (pass.hpp, README.md).
//
// What SafepointsPass does to each function it instruments (a definition
// the module owns exactly: not a declaration, not available_externally,
// not a linkonce or weak original, not naked, not a declared boundary):
//
// 1. Loops. Each natural loop is costed in IR instructions (a call counts
//    --managed-safepoints-call-cost more). A loop whose maximum trip count
//    scalar evolution proves, times its cost (with its unpolled inner
//    loops'), stays within --managed-safepoints-interval gets no poll; its
//    work counts toward its parent's. Any other loop is polled:
//    - strip-mined when it is innermost, makes no call, and its latch
//      exits on its induction variable (step +1 or -1, compared with a
//      loop-invariant bound by <, > or !=): the inner strip runs at most K
//      iterations with its own compare as the only branch (K = interval /
//      cost), and the poll runs once per strip, in the block that starts
//      the next one;
//    - otherwise polled before each latch's terminator.
//    A loop with a polled loop inside it is polled too, so a path between
//    two polls runs at most one strip, or one iteration of a polled loop,
//    plus the unpolled work around it.
//    An irreducible cycle (which LoopInfo does not see) is polled at its
//    header: every closed walk through it passes the header of the
//    smallest cycle that contains it.
// 2. Entry. A function that makes any call (other than to an intrinsic or
//    inline assembly) polls at its entry, after its static allocas, so
//    recursion through it, across units included, passes a poll per call.
// 3. Calls. A call to code the profile did not instrument is bracketed:
//    the foreign depth rises by one before it and falls after the return,
//    then a poll. A direct call to a definition the module owns exactly
//    (instrumented here) or to STXlib (--managed-safepoints-aware: STXlib
//    decides its own safe points) is not bracketed. A direct call to a
//    linkonce_odr or weak_odr definition goes to an internal copy of it,
//    named <name>.stxlib_managed and instrumented here, so the linker's
//    choice of another unit's uninstrumented copy cannot bypass the
//    profile. Any other call (a declaration, an interposable definition,
//    an indirect call) is bracketed by a check of its target: inside this
//    module's instrumented section (the mark below) it is a plain call;
//    outside, the depth rises by one. A call to a declared boundary is
//    always bracketed. Setjmp-like calls (returns_twice) are not
//    bracketed: their second return would take the depth back twice.
//    The host lock calls in lock_table also count the locks the thread
//    holds (foreign_locks), so a poll never acts while one is held.
// The record (managed_poll.hpp, abi_version 2): ELF and Mach-O reach the
// thread-local record stxlib_state shares; COFF, where no module can share
// one, loads its module's pointer stxlib_managed_poll_words_at and calls
// stxlib_managed_poll_resolve (cold) while it is null. Either way the
// address is computed once, at the entry after the static allocas.
//
// 4. The mark: the function attribute "stxlib-managed" and the profile's
//    section (ELF stxlib_managed_text, Mach-O __TEXT,__stxmanaged, COFF
//    .text$stxmanaged_m), unless the function already names a section.
//
// Refused, as an error: a call that must be bracketed and is an invoke
// (the profile needs -fno-exceptions, STXC-EXC) or a musttail call.
//
// Which functions, and when. BoundariesPass runs where a unit's pipeline
// starts and tags every definition of the unit (boundaries excepted) with
// "stxlib-managed-pending": the unit is profiled. SafepointsPass instruments
// exactly the pending functions, replaces the tag with the mark and drops
// every tag left, so whatever pipeline runs it, and however often, each
// function is instrumented once:
//   no LTO                 instrumented at the end of the unit's pipeline
//   ThinLTO, full LTO      --managed-safepoints-lto=prelink (the default):
//                          at the end of the pre-link pipeline, in the
//                          compiler; the LTO backend finds nothing pending.
//                          =backend: the pre-link pipeline only tags, and
//                          the backend (ThinLTO's per-module pipeline, full
//                          LTO's merged module) instruments after its own
//                          inlining and vectorisation; the linker must then
//                          run the pass (a toolchain with the pass built
//                          in: its LTO backend links the same extension)
// Inside an LTO backend a definition without the tag is code from a unit
// the profile did not compile: a call to it is foreign.
//
// Two forms. Loaded as a plugin (-fpass-plugin) the profile is on for every
// unit the plugin compiles. Built into a toolchain (LLVM's static extension,
// LLVM_STXLIBMANAGEDSAFEPOINTS_LINK_INTO_TOOLS) it is on only in units given
// -mllvm -managed-safepoints-enable, and only then do its passes join a
// pipeline: without the switch every pipeline is LLVM's own. Under
// --managed-safepoints-lto=backend the linker's LTO backend must be given the
// switch too (-Wl,-mllvm,-managed-safepoints-enable; lld-link
// /mllvm:-managed-safepoints-enable).

#include "pass.hpp"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Analysis/CycleAnalysis.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Comdat.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassInstrumentation.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/ValueMapper.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace stxlib_managed {
namespace {

llvm::cl::opt<unsigned> interval_option(
    "managed-safepoints-interval", llvm::cl::init(16384U),
    llvm::cl::desc("The most IR instructions a path may run between two polls (an estimate: calls count "
                   "--managed-safepoints-call-cost each)"));
llvm::cl::opt<unsigned> call_cost_option("managed-safepoints-call-cost", llvm::cl::init(64U),
                                         llvm::cl::desc("What a call adds to a loop's cost, in IR instructions"));
llvm::cl::opt<bool> enable_option(
    "managed-safepoints-enable", llvm::cl::init(false),
    llvm::cl::desc("Compile this unit under the ManagedThread safe-point profile (the built-in form; a loaded "
                   "plugin is always on)"));
llvm::cl::opt<std::string> lto_option(
    "managed-safepoints-lto", llvm::cl::init("prelink"),
    llvm::cl::desc("Under LTO, where the profile instruments: prelink (in the compiler) or backend (in the LTO "
                   "backend, which must run the pass)"));
llvm::cl::opt<std::string> aware_option(
    "managed-safepoints-aware", llvm::cl::init("_ZN6stxlib,stxlib_,@stxlib@@"),
    llvm::cl::desc("Comma-separated symbol patterns of code that is not foreign (STXlib, which decides its own "
                   "safe points): a prefix; one starting _ZN also matches with K, V, R or O after _ZN; one "
                   "starting @ matches anywhere in the name (MSVC)"));

constexpr const char* instrumented_attribute = "stxlib-managed";
constexpr const char* boundary_attribute = "stxlib-managed-boundary";
constexpr const char* pending_attribute = "stxlib-managed-pending";
constexpr const char* boundary_annotation = "stxlib.managed.boundary";
constexpr const char* words_name = "stxlib_managed_poll_words";
constexpr const char* slow_name = "stxlib_managed_poll_slow";
// COFF (abi_version 2): each module's pointer to the record, and the call
// that sets it.
constexpr const char* words_at_name = "stxlib_managed_poll_words_at";
constexpr const char* resolve_name = "stxlib_managed_poll_resolve";
constexpr const char* own_prefix = "stxlib_managed_";
constexpr const char* clone_suffix = ".stxlib_managed";
constexpr unsigned depth_offset = 4U;
constexpr unsigned locks_offset = 8U;
constexpr unsigned words_bytes = 16U;

enum class Format { elf, macho, coff, none };

enum class Bracket { none, fixed, checked };

enum class LockAction { none, acquire, release };

// How a lock call says it took the lock.
enum class LockSuccess { always, zero, non_zero };

struct LockEntry {
    const char* name;
    LockAction action;
    LockSuccess success;
};

// The host lock calls whose held spans count in foreign_locks. A lock
// taken by a call not listed here is not counted: a poll may then act while
// it is held, and the lock stays held after the kill.
constexpr std::array<LockEntry, 51> lock_table{{
    {"pthread_mutex_lock", LockAction::acquire, LockSuccess::zero},
    {"pthread_mutex_trylock", LockAction::acquire, LockSuccess::zero},
    {"pthread_mutex_timedlock", LockAction::acquire, LockSuccess::zero},
    {"pthread_mutex_unlock", LockAction::release, LockSuccess::always},
    {"pthread_rwlock_rdlock", LockAction::acquire, LockSuccess::zero},
    {"pthread_rwlock_wrlock", LockAction::acquire, LockSuccess::zero},
    {"pthread_rwlock_tryrdlock", LockAction::acquire, LockSuccess::zero},
    {"pthread_rwlock_trywrlock", LockAction::acquire, LockSuccess::zero},
    {"pthread_rwlock_timedrdlock", LockAction::acquire, LockSuccess::zero},
    {"pthread_rwlock_timedwrlock", LockAction::acquire, LockSuccess::zero},
    {"pthread_rwlock_unlock", LockAction::release, LockSuccess::always},
    {"pthread_spin_lock", LockAction::acquire, LockSuccess::zero},
    {"pthread_spin_trylock", LockAction::acquire, LockSuccess::zero},
    {"pthread_spin_unlock", LockAction::release, LockSuccess::always},
    {"flockfile", LockAction::acquire, LockSuccess::always},
    {"ftrylockfile", LockAction::acquire, LockSuccess::zero},
    {"funlockfile", LockAction::release, LockSuccess::always},
    {"os_unfair_lock_lock", LockAction::acquire, LockSuccess::always},
    {"os_unfair_lock_trylock", LockAction::acquire, LockSuccess::non_zero},
    {"os_unfair_lock_unlock", LockAction::release, LockSuccess::always},
    {"EnterCriticalSection", LockAction::acquire, LockSuccess::always},
    {"TryEnterCriticalSection", LockAction::acquire, LockSuccess::non_zero},
    {"LeaveCriticalSection", LockAction::release, LockSuccess::always},
    {"AcquireSRWLockExclusive", LockAction::acquire, LockSuccess::always},
    {"AcquireSRWLockShared", LockAction::acquire, LockSuccess::always},
    {"TryAcquireSRWLockExclusive", LockAction::acquire, LockSuccess::non_zero},
    {"TryAcquireSRWLockShared", LockAction::acquire, LockSuccess::non_zero},
    {"ReleaseSRWLockExclusive", LockAction::release, LockSuccess::always},
    {"ReleaseSRWLockShared", LockAction::release, LockSuccess::always},
    // The MSVC STL's mutex (_Thrd_success is 0).
    {"_Mtx_lock", LockAction::acquire, LockSuccess::zero},
    {"_Mtx_trylock", LockAction::acquire, LockSuccess::zero},
    {"_Mtx_timedlock", LockAction::acquire, LockSuccess::zero},
    {"_Mtx_unlock", LockAction::release, LockSuccess::always},
    // libc++'s mutexes, defined in its library (std::__1).
    {"_ZNSt3__15mutex4lockEv", LockAction::acquire, LockSuccess::always},
    {"_ZNSt3__15mutex8try_lockEv", LockAction::acquire, LockSuccess::non_zero},
    {"_ZNSt3__15mutex6unlockEv", LockAction::release, LockSuccess::always},
    {"_ZNSt3__115recursive_mutex4lockEv", LockAction::acquire, LockSuccess::always},
    {"_ZNSt3__115recursive_mutex8try_lockEv", LockAction::acquire, LockSuccess::non_zero},
    {"_ZNSt3__115recursive_mutex6unlockEv", LockAction::release, LockSuccess::always},
    {"_ZNSt3__111timed_mutex4lockEv", LockAction::acquire, LockSuccess::always},
    {"_ZNSt3__111timed_mutex8try_lockEv", LockAction::acquire, LockSuccess::non_zero},
    {"_ZNSt3__111timed_mutex6unlockEv", LockAction::release, LockSuccess::always},
    {"_ZNSt3__112shared_mutex4lockEv", LockAction::acquire, LockSuccess::always},
    {"_ZNSt3__112shared_mutex8try_lockEv", LockAction::acquire, LockSuccess::non_zero},
    {"_ZNSt3__112shared_mutex6unlockEv", LockAction::release, LockSuccess::always},
    {"_ZNSt3__112shared_mutex11lock_sharedEv", LockAction::acquire, LockSuccess::always},
    {"_ZNSt3__112shared_mutex15try_lock_sharedEv", LockAction::acquire, LockSuccess::non_zero},
    {"_ZNSt3__112shared_mutex13unlock_sharedEv", LockAction::release, LockSuccess::always},
    {"_ZNSt3__115recursive_timed_mutex4lockEv", LockAction::acquire, LockSuccess::always},
    {"_ZNSt3__115recursive_timed_mutex8try_lockEv", LockAction::acquire, LockSuccess::non_zero},
    {"_ZNSt3__115recursive_timed_mutex6unlockEv", LockAction::release, LockSuccess::always},
}};

[[nodiscard]] const LockEntry* lock_entry(llvm::StringRef name) {
    for (const LockEntry& entry : lock_table) {
        if (name == entry.name) {
            return &entry;
        }
    }
    return nullptr;
}

[[nodiscard]] std::uint64_t saturating_add(const std::uint64_t left, const std::uint64_t right) {
    const std::uint64_t most = std::numeric_limits<std::uint64_t>::max();
    if (left > most - right) {
        return most;
    }
    return left + right;
}

[[nodiscard]] std::uint64_t saturating_multiply(const std::uint64_t left, const std::uint64_t right) {
    const std::uint64_t most = std::numeric_limits<std::uint64_t>::max();
    if (left != 0U && right > most / left) {
        return most;
    }
    return left * right;
}

// Whether `name` is code that decides its own safe points (STXlib).
[[nodiscard]] bool aware(llvm::StringRef name) {
    llvm::SmallVector<llvm::StringRef, 8> patterns;
    llvm::StringRef(aware_option).split(patterns, ',', -1, false);
    for (llvm::StringRef pattern : patterns) {
        pattern = pattern.trim();
        if (pattern.empty()) {
            continue;
        }
        if (pattern.starts_with("@")) {
            if (name.contains(pattern)) {
                return true;
            }
            continue;
        }
        if (pattern.starts_with("_ZN") && name.starts_with("_ZN")) {
            llvm::StringRef rest = name.drop_front(3U);
            while (!rest.empty() && (rest.front() == 'K' || rest.front() == 'V' || rest.front() == 'R'
                                     || rest.front() == 'O')) {
                rest = rest.drop_front(1U);
            }
            if (rest.starts_with(pattern.drop_front(3U))) {
                return true;
            }
            continue;
        }
        if (name.starts_with(pattern)) {
            return true;
        }
    }
    return false;
}

// ---- the module's profile objects ---------------------------------------------------

struct ModuleState {
    llvm::Module& module;
    llvm::LLVMContext& context;
    Format format;
    llvm::IntegerType* byte_type;
    llvm::IntegerType* word_type;
    llvm::IntegerType* address_type;
    llvm::MDNode* unlikely;
    llvm::GlobalVariable* words;
    llvm::Function* slow;
    llvm::Constant* begin;
    llvm::Constant* end;
    bool range_made;
    std::map<llvm::Function*, llvm::Function*> clones;
    std::vector<llvm::Function*> worklist;
    llvm::GlobalVariable* words_at;
    llvm::Function* resolve;
};

[[nodiscard]] Format format_of(const llvm::Module& module) {
    const llvm::Triple triple(module.getTargetTriple());
    if (triple.isOSBinFormatELF()) {
        return Format::elf;
    }
    if (triple.isOSBinFormatMachO()) {
        return Format::macho;
    }
    if (triple.isOSBinFormatCOFF()) {
        return Format::coff;
    }
    return Format::none;
}

[[nodiscard]] llvm::StringRef function_section(const Format format) {
    switch (format) {
    case Format::elf:
        return "stxlib_managed_text";
    case Format::macho:
        return "__TEXT,__stxmanaged,regular,pure_instructions";
    case Format::coff:
        return ".text$stxmanaged_m";
    case Format::none:
        return "";
    }
    return "";
}

// The calling thread's record (managed_poll.hpp), declared on first use.
[[nodiscard]] llvm::GlobalVariable& words_global(ModuleState& state) {
    if (state.words == nullptr) {
        state.words = state.module.getNamedGlobal(words_name);
    }
    if (state.words == nullptr) {
        llvm::ArrayType* type = llvm::ArrayType::get(state.byte_type, words_bytes);
        // The module owns its globals (LLVM's API: a global made with the
        // module is added to it).
        state.words = new llvm::GlobalVariable(state.module, type, false, llvm::GlobalValue::ExternalLinkage,
                                               nullptr, words_name, nullptr,
                                               llvm::GlobalValue::GeneralDynamicTLSModel);
        (*state.words).setAlignment(llvm::Align(16U));
    }
    return *state.words;
}

// COFF: the module's own pointer to the calling thread's record, null until
// resolved (managed_poll.hpp, abi_version 2). Defined in the module by
// STXlib's runtime, so it is dso_local.
[[nodiscard]] llvm::GlobalVariable& words_at_global(ModuleState& state) {
    if (state.words_at == nullptr) {
        state.words_at = state.module.getNamedGlobal(words_at_name);
    }
    if (state.words_at == nullptr) {
        llvm::PointerType* type = llvm::PointerType::getUnqual(state.context);
        state.words_at = new llvm::GlobalVariable(state.module, type, false, llvm::GlobalValue::ExternalLinkage,
                                                  nullptr, words_at_name, nullptr,
                                                  llvm::GlobalValue::GeneralDynamicTLSModel);
        (*state.words_at).setAlignment(llvm::Align(8U));
        (*state.words_at).setDSOLocal(true);
    }
    return *state.words_at;
}

[[nodiscard]] llvm::Function& resolve_function(ModuleState& state) {
    if (state.resolve == nullptr) {
        llvm::FunctionType* type = llvm::FunctionType::get(llvm::PointerType::getUnqual(state.context), false);
        llvm::FunctionCallee callee = state.module.getOrInsertFunction(resolve_name, type);
        state.resolve = llvm::cast<llvm::Function>(callee.getCallee());
        (*state.resolve).addFnAttr(llvm::Attribute::Cold);
        (*state.resolve).addFnAttr(llvm::Attribute::NoUnwind);
        (*state.resolve).addRetAttr(llvm::Attribute::NonNull);
        (*state.resolve).setDSOLocal(true);
    }
    return *state.resolve;
}

[[nodiscard]] llvm::Function& slow_path(ModuleState& state) {
    if (state.slow == nullptr) {
        llvm::FunctionType* type = llvm::FunctionType::get(llvm::Type::getVoidTy(state.context), false);
        llvm::FunctionCallee callee = state.module.getOrInsertFunction(slow_name, type);
        state.slow = llvm::cast<llvm::Function>(callee.getCallee());
        (*state.slow).addFnAttr(llvm::Attribute::Cold);
        (*state.slow).addFnAttr(llvm::Attribute::NoUnwind);
    }
    return *state.slow;
}

// A COFF marker: one byte in a grouped .text section, comdat-any so each
// image keeps one. The two markers differ, so identical-code folding cannot
// merge them.
[[nodiscard]] llvm::Constant* coff_marker(ModuleState& state, llvm::StringRef name, llvm::StringRef section,
                                          const std::uint64_t value) {
    llvm::GlobalVariable* marker = state.module.getNamedGlobal(name);
    if (marker == nullptr) {
        marker = new llvm::GlobalVariable(state.module, state.byte_type, true,
                                          llvm::GlobalValue::LinkOnceODRLinkage,
                                          llvm::ConstantInt::get(state.byte_type, value), name);
        (*marker).setSection(section);
        llvm::Comdat* comdat = state.module.getOrInsertComdat(name);
        (*comdat).setSelectionKind(llvm::Comdat::Any);
        (*marker).setComdat(comdat);
    }
    return marker;
}

[[nodiscard]] llvm::Constant* linker_symbol(ModuleState& state, llvm::StringRef name) {
    llvm::GlobalVariable* symbol = state.module.getNamedGlobal(name);
    if (symbol == nullptr) {
        symbol = new llvm::GlobalVariable(state.module, state.byte_type, true, llvm::GlobalValue::ExternalLinkage,
                                          nullptr, name);
        if (state.format == Format::elf) {
            (*symbol).setVisibility(llvm::GlobalValue::HiddenVisibility);
        }
    }
    return symbol;
}

// The bounds of this module's instrumented section, or false where the
// format has none (every call outside the module is then foreign).
[[nodiscard]] bool range(ModuleState& state, llvm::Constant*& begin, llvm::Constant*& end) {
    if (!state.range_made) {
        state.range_made = true;
        switch (state.format) {
        case Format::elf:
            state.begin = linker_symbol(state, "__start_stxlib_managed_text");
            state.end = linker_symbol(state, "__stop_stxlib_managed_text");
            break;
        case Format::macho:
            state.begin = linker_symbol(state, "\x01section$start$__TEXT$__stxmanaged");
            state.end = linker_symbol(state, "\x01section$end$__TEXT$__stxmanaged");
            break;
        case Format::coff:
            state.begin = coff_marker(state, "__stxlib_managed_begin", ".text$stxmanaged_a", 0xA5U);
            state.end = coff_marker(state, "__stxlib_managed_end", ".text$stxmanaged_z", 0x5AU);
            break;
        case Format::none:
            break;
        }
    }
    begin = state.begin;
    end = state.end;
    return begin != nullptr && end != nullptr;
}

// ---- what a function gets ---------------------------------------------------------

struct StripPlan {
    llvm::BasicBlock* header;
    llvm::BasicBlock* latch;
    llvm::BasicBlock* preheader;
    llvm::BasicBlock* exit;
    llvm::BranchInst* branch;
    llvm::ICmpInst* compare;
    llvm::PHINode* induction;
    llvm::Value* next;
    llvm::Value* bound;
    // The induction variable continues while predicate(value, bound).
    llvm::CmpInst::Predicate predicate;
    bool increasing;
    // Which of the latch branch's successors is the header.
    unsigned header_index;
    std::uint64_t strip;
};

struct CallPlan {
    llvm::CallBase* call;
    llvm::Function* redirect;
    llvm::Value* target;
    Bracket bracket;
    LockAction lock;
    LockSuccess success;
};

struct FunctionPlan {
    std::vector<StripPlan> strips;
    std::vector<llvm::Instruction*> latch_polls;
    std::vector<llvm::BasicBlock*> cycle_headers;
    std::vector<CallPlan> calls;
    bool entry_poll = false;
};

struct LoopResult {
    std::uint64_t work = 0U;
    bool polled = false;
};

[[nodiscard]] bool instrumentable(const llvm::Function& function) {
    if (function.isDeclaration() || function.hasAvailableExternallyLinkage()) {
        return false;
    }
    if (function.hasFnAttribute(instrumented_attribute) || function.hasFnAttribute(boundary_attribute)) {
        return false;
    }
    if (function.hasFnAttribute(llvm::Attribute::Naked) || !function.hasExactDefinition()) {
        return false;
    }
    if (!function.hasFnAttribute(pending_attribute)) {
        return false;
    }
    return !function.getName().starts_with(own_prefix);
}

// Whether this run instruments, or has instrumented, `function`.
[[nodiscard]] bool profiled(const llvm::Function& function) {
    const bool result =
        function.hasFnAttribute(instrumented_attribute) || function.hasFnAttribute(pending_attribute);
    return result;
}

// The induction shape strip-mining needs (the header comment, 1), or false.
[[nodiscard]] bool match_strip(llvm::Loop& loop, StripPlan& plan) {
    if (!loop.getSubLoops().empty()) {
        return false;
    }
    llvm::BasicBlock* header = loop.getHeader();
    llvm::BasicBlock* preheader = loop.getLoopPreheader();
    llvm::BasicBlock* latch = loop.getLoopLatch();
    if (header == nullptr || preheader == nullptr || latch == nullptr || (*header).isEHPad()) {
        return false;
    }
    for (llvm::BasicBlock* block : loop.blocks()) {
        for (llvm::Instruction& instruction : *block) {
            const llvm::CallBase* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            if (call != nullptr && !llvm::isa<llvm::IntrinsicInst>(call)) {
                return false;
            }
        }
    }
    llvm::BranchInst* branch = llvm::dyn_cast<llvm::BranchInst>((*latch).getTerminator());
    if (branch == nullptr || !(*branch).isConditional()) {
        return false;
    }
    unsigned header_index = 0U;
    if ((*branch).getSuccessor(0U) == header) {
        header_index = 0U;
    } else if ((*branch).getSuccessor(1U) == header) {
        header_index = 1U;
    } else {
        return false;
    }
    llvm::BasicBlock* exit = (*branch).getSuccessor(1U - header_index);
    if (loop.contains(exit)) {
        return false;
    }
    // The latch must be this loop's alone: an exit to an enclosing loop's
    // header would make it that loop's latch too.
    const llvm::Loop* parent = loop.getParentLoop();
    if (parent != nullptr && exit == (*parent).getHeader()) {
        return false;
    }
    llvm::ICmpInst* compare = llvm::dyn_cast<llvm::ICmpInst>((*branch).getCondition());
    if (compare == nullptr) {
        return false;
    }
    for (unsigned side = 0U; side < 2U; ++side) {
        llvm::BinaryOperator* next = llvm::dyn_cast<llvm::BinaryOperator>((*compare).getOperand(side));
        llvm::Value* bound = (*compare).getOperand(1U - side);
        if (next == nullptr || (*next).getOpcode() != llvm::Instruction::Add || !loop.contains(next)
            || !loop.isLoopInvariant(bound)) {
            continue;
        }
        llvm::PHINode* induction = nullptr;
        const llvm::ConstantInt* step = nullptr;
        for (unsigned operand = 0U; operand < 2U; ++operand) {
            llvm::PHINode* phi = llvm::dyn_cast<llvm::PHINode>((*next).getOperand(operand));
            const llvm::ConstantInt* constant = llvm::dyn_cast<llvm::ConstantInt>((*next).getOperand(1U - operand));
            if (phi != nullptr && constant != nullptr && (*phi).getParent() == header) {
                induction = phi;
                step = constant;
            }
        }
        if (induction == nullptr || (*induction).getIncomingValueForBlock(latch) != next) {
            continue;
        }
        const llvm::IntegerType* type = llvm::dyn_cast<llvm::IntegerType>((*induction).getType());
        if (type == nullptr || (*type).getBitWidth() < 8U) {
            continue;
        }
        llvm::CmpInst::Predicate predicate = (*compare).getPredicate();
        if (side == 1U) {
            predicate = llvm::CmpInst::getSwappedPredicate(predicate);
        }
        if (header_index == 1U) {
            predicate = llvm::CmpInst::getInversePredicate(predicate);
        }
        bool increasing = false;
        if ((*step).isOne()) {
            increasing = true;
            if (predicate != llvm::CmpInst::ICMP_ULT && predicate != llvm::CmpInst::ICMP_SLT
                && predicate != llvm::CmpInst::ICMP_NE) {
                continue;
            }
        } else if ((*step).isMinusOne()) {
            increasing = false;
            if (predicate != llvm::CmpInst::ICMP_UGT && predicate != llvm::CmpInst::ICMP_SGT
                && predicate != llvm::CmpInst::ICMP_NE) {
                continue;
            }
        } else {
            continue;
        }
        plan.header = header;
        plan.latch = latch;
        plan.preheader = preheader;
        plan.exit = exit;
        plan.branch = branch;
        plan.compare = compare;
        plan.induction = induction;
        plan.next = next;
        plan.bound = bound;
        plan.predicate = predicate;
        plan.increasing = increasing;
        plan.header_index = header_index;
        plan.strip = 0U;
        return true;
    }
    return false;
}

// The irreducible cycles' headers, and the innermost natural loop around
// each (which then counts as holding a polled loop).
void plan_cycles(FunctionPlan& plan, const llvm::CycleInfo& cycles, const llvm::LoopInfo& loops,
                 std::set<const llvm::Loop*>& irreducible) {
    std::vector<const llvm::Cycle*> pending;
    for (const llvm::Cycle* top : cycles.toplevel_cycles()) {
        pending.push_back(top);
    }
    std::set<const llvm::BasicBlock*> seen;
    while (!pending.empty()) {
        const llvm::Cycle* cycle = pending.back();
        pending.pop_back();
        if (!(*cycle).isReducible()) {
            llvm::BasicBlock* header = (*cycle).getHeader();
            if (seen.insert(header).second) {
                plan.cycle_headers.push_back(header);
            }
            const llvm::Loop* around = loops.getLoopFor(header);
            if (around != nullptr) {
                irreducible.insert(around);
            }
        }
        for (const llvm::Cycle* child : (*cycle).children()) {
            pending.push_back(child);
        }
    }
}

void plan_loops(FunctionPlan& plan, const llvm::LoopInfo& loops, llvm::ScalarEvolution& evolution,
                const std::set<const llvm::Loop*>& irreducible) {
    const std::uint64_t interval = interval_option;
    const std::uint64_t call_cost = call_cost_option;
    std::map<const llvm::Loop*, LoopResult> results;
    std::set<const llvm::Instruction*> chosen;
    const llvm::SmallVector<llvm::Loop*, 4> order = loops.getLoopsInPreorder();
    // Inner loops before the loops around them.
    for (std::size_t index = order.size(); index > 0U; --index) {
        llvm::Loop& loop = *order[index - 1U];
        std::uint64_t own = 0U;
        for (llvm::BasicBlock* block : loop.blocks()) {
            if (loops.getLoopFor(block) != &loop) {
                continue;
            }
            for (llvm::Instruction& instruction : *block) {
                own = saturating_add(own, 1U);
                const llvm::CallBase* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                if (call != nullptr && !llvm::isa<llvm::IntrinsicInst>(call)) {
                    own = saturating_add(own, call_cost);
                }
            }
        }
        bool inner_polled = irreducible.count(&loop) != 0U;
        std::uint64_t inner_work = 0U;
        for (const llvm::Loop* sub : loop.getSubLoops()) {
            const LoopResult& inner = results[sub];
            if (inner.polled) {
                inner_polled = true;
            } else {
                inner_work = saturating_add(inner_work, inner.work);
            }
        }
        const std::uint64_t cost = saturating_add(own, inner_work);
        const std::uint64_t trips = evolution.getSmallConstantMaxTripCount(&loop);
        LoopResult result;
        if (!inner_polled && trips != 0U && saturating_multiply(trips, cost) <= interval) {
            result.work = saturating_multiply(trips, cost);
            result.polled = false;
            results[&loop] = result;
            continue;
        }
        result.polled = true;
        results[&loop] = result;
        StripPlan strip{};
        std::uint64_t size = cost == 0U ? interval : interval / cost;
        if (!inner_polled && size > 1U && match_strip(loop, strip)) {
            const unsigned bits = (*llvm::cast<llvm::IntegerType>((*strip.induction).getType())).getBitWidth();
            const std::uint64_t most = bits >= 64U ? (static_cast<std::uint64_t>(1) << 62U)
                                                   : (static_cast<std::uint64_t>(1) << (bits - 2U));
            strip.strip = size < most ? size : most;
            plan.strips.push_back(strip);
            continue;
        }
        llvm::SmallVector<llvm::BasicBlock*, 4> latches;
        loop.getLoopLatches(latches);
        for (llvm::BasicBlock* latch : latches) {
            llvm::Instruction* terminator = (*latch).getTerminator();
            if (chosen.insert(terminator).second) {
                plan.latch_polls.push_back(terminator);
            }
        }
    }
}

void refuse(llvm::Function& function, const llvm::Instruction& at, const llvm::Twine& message) {
    function.getContext().diagnose(
        llvm::DiagnosticInfoUnsupported(function, message, llvm::DiagnosticLocation(at.getDebugLoc())));
}

[[nodiscard]] llvm::Function* clone_of(ModuleState& state, llvm::Function& original) {
    const std::map<llvm::Function*, llvm::Function*>::const_iterator found = state.clones.find(&original);
    if (found != state.clones.end()) {
        return (*found).second;
    }
    const std::string name = (original.getName() + clone_suffix).str();
    llvm::Function* existing = state.module.getFunction(name);
    if (existing != nullptr && !(*existing).isDeclaration()) {
        state.clones[&original] = existing;
        return existing;
    }
    llvm::ValueToValueMapTy map;
    llvm::Function* copy = llvm::CloneFunction(&original, map);
    (*copy).setName(name);
    (*copy).setLinkage(llvm::GlobalValue::InternalLinkage);
    (*copy).setComdat(nullptr);
    (*copy).setVisibility(llvm::GlobalValue::DefaultVisibility);
    (*copy).setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    // A copy made for profiled code is profiled code.
    (*copy).removeFnAttr(instrumented_attribute);
    (*copy).addFnAttr(pending_attribute);
    state.clones[&original] = copy;
    state.worklist.push_back(copy);
    return copy;
}

// What a call gets (the header comment, 3); `leaf` becomes false for any
// call other than to an intrinsic or inline assembly.
[[nodiscard]] CallPlan plan_call(ModuleState& state, llvm::Function& function, llvm::CallBase& call, bool& leaf) {
    CallPlan plan{&call, nullptr, nullptr, Bracket::none, LockAction::none, LockSuccess::always};
    if (call.isInlineAsm() || llvm::isa<llvm::CallBrInst>(call) || llvm::isa<llvm::IntrinsicInst>(call)) {
        return plan;
    }
    llvm::Value* called = (*call.getCalledOperand()).stripPointerCasts();
    llvm::GlobalAlias* alias = llvm::dyn_cast<llvm::GlobalAlias>(called);
    if (alias != nullptr && (*alias).getAliasee() != nullptr && !(*alias).isInterposable()) {
        called = (*(*alias).getAliasee()).stripPointerCasts();
    }
    llvm::Function* callee = llvm::dyn_cast<llvm::Function>(called);
    if (callee != nullptr && ((*callee).isIntrinsic() || (*callee).getName() == slow_name)) {
        return plan;
    }
    leaf = false;
    if (callee != nullptr && (*callee).hasFnAttribute(llvm::Attribute::ReturnsTwice)) {
        return plan;
    }
    if (callee == nullptr) {
        plan.bracket = Bracket::checked;
        plan.target = called;
    } else if ((*callee).hasFnAttribute(boundary_attribute)) {
        plan.bracket = Bracket::fixed;
    } else if (!(*callee).isDeclaration() && !(*callee).hasAvailableExternallyLinkage()) {
        const bool odr = (*callee).hasLinkOnceODRLinkage() || (*callee).hasWeakODRLinkage();
        if ((*callee).hasExactDefinition() && profiled(*callee)) {
            plan.bracket = Bracket::none;
        } else if ((*callee).hasExactDefinition() && !odr) {
            // Uninstrumented code merged into this module (an LTO backend).
            plan.bracket = Bracket::fixed;
        } else if (odr && !(*callee).hasFnAttribute(llvm::Attribute::Naked)) {
            plan.redirect = clone_of(state, *callee);
        } else {
            plan.bracket = Bracket::checked;
            plan.target = callee;
        }
    } else if (aware((*callee).getName())) {
        plan.bracket = Bracket::none;
    } else {
        plan.bracket = Bracket::checked;
        plan.target = callee;
    }
    if (callee != nullptr) {
        const LockEntry* entry = lock_entry((*callee).getName());
        if (entry != nullptr) {
            plan.lock = (*entry).action;
            plan.success = (*entry).success;
            if (plan.bracket == Bracket::none && plan.redirect == nullptr) {
                plan.bracket = Bracket::checked;
                plan.target = callee;
            }
        }
    }
    if (plan.bracket != Bracket::none && llvm::isa<llvm::InvokeInst>(call)) {
        refuse(function, call,
               "stxlib managed profile: a call to code the profile did not instrument may unwind here; build "
               "the content with -fno-exceptions (STXC-EXC)");
        plan.bracket = Bracket::none;
        plan.lock = LockAction::none;
    }
    const llvm::CallInst* plain = llvm::dyn_cast<llvm::CallInst>(&call);
    if (plan.bracket != Bracket::none && plain != nullptr && (*plain).isMustTailCall()) {
        refuse(function, call,
               "stxlib managed profile: a musttail call to code the profile did not instrument cannot be "
               "bracketed");
        plan.bracket = Bracket::none;
        plan.lock = LockAction::none;
    }
    return plan;
}

// ---- emission ---------------------------------------------------------------------

[[nodiscard]] llvm::Value* word_at(llvm::IRBuilder<>& builder, ModuleState& state, llvm::Value& words,
                                   const unsigned offset, const char* name) {
    llvm::Value* result = builder.CreateConstInBoundsGEP1_32(state.byte_type, &words, offset, name);
    return result;
}

[[nodiscard]] llvm::LoadInst* load_word(llvm::IRBuilder<>& builder, ModuleState& state, llvm::Value* address,
                                        const char* name) {
    llvm::LoadInst* load = builder.CreateAlignedLoad(state.word_type, address, llvm::Align(4U), name);
    (*load).setAtomic(llvm::AtomicOrdering::Monotonic);
    return load;
}

void store_word(llvm::IRBuilder<>& builder, llvm::Value* value, llvm::Value* address) {
    llvm::StoreInst* store = builder.CreateAlignedStore(value, address, llvm::Align(4U));
    (*store).setAtomic(llvm::AtomicOrdering::Monotonic);
}

// The poll, before `before`: a relaxed load of condemn and a branch,
// predicted not taken, to the slow path.
void emit_poll(ModuleState& state, llvm::Value& words, llvm::Instruction& before) {
    llvm::IRBuilder<> builder(&before);
    llvm::LoadInst* condemn = load_word(builder, state, &words, "stxlib.condemn");
    llvm::Value* condemned =
        builder.CreateICmpNE(condemn, llvm::ConstantInt::get(state.word_type, 0U), "stxlib.condemned");
    llvm::Instruction* slow_branch =
        llvm::SplitBlockAndInsertIfThen(condemned, before.getIterator(), false, state.unlikely);
    llvm::IRBuilder<> slow(slow_branch);
    llvm::CallInst* call = slow.CreateCall(&slow_path(state));
    (*call).addFnAttr(llvm::Attribute::Cold);
    (*call).setDoesNotThrow();
}

// One when `target` lies outside this module's instrumented section, zero
// inside it.
[[nodiscard]] llvm::Value* checked_step(llvm::IRBuilder<>& builder, ModuleState& state, llvm::Value& target) {
    llvm::Constant* begin = nullptr;
    llvm::Constant* end = nullptr;
    if (!range(state, begin, end)) {
        return llvm::ConstantInt::get(state.word_type, 1U);
    }
    llvm::Value* address = builder.CreatePtrToInt(&target, state.address_type, "stxlib.target");
    llvm::Value* from = builder.CreatePtrToInt(begin, state.address_type);
    llvm::Value* to = builder.CreatePtrToInt(end, state.address_type);
    llvm::Value* above = builder.CreateICmpUGE(address, from, "stxlib.above");
    llvm::Value* below = builder.CreateICmpULT(address, to, "stxlib.below");
    llvm::Value* inside = builder.CreateAnd(above, below, "stxlib.inside");
    llvm::Value* outside = builder.CreateNot(inside, "stxlib.outside");
    llvm::Value* result = builder.CreateZExt(outside, state.word_type, "stxlib.step");
    return result;
}

void emit_call(ModuleState& state, llvm::Value* words, const CallPlan& plan) {
    llvm::CallBase& call = *plan.call;
    if (plan.redirect != nullptr) {
        call.setCalledFunction(plan.redirect);
    }
    if (words == nullptr || (plan.bracket == Bracket::none && plan.lock == LockAction::none)) {
        return;
    }
    llvm::Value* step = nullptr;
    if (plan.bracket != Bracket::none) {
        llvm::IRBuilder<> before(&call);
        if (plan.bracket == Bracket::fixed) {
            step = llvm::ConstantInt::get(state.word_type, 1U);
        } else {
            step = checked_step(before, state, *plan.target);
        }
        llvm::Value* depth = word_at(before, state, *words, depth_offset, "stxlib.depth.word");
        llvm::LoadInst* old = load_word(before, state, depth, "stxlib.depth");
        store_word(before, before.CreateAdd(old, step, "stxlib.depth.in"), depth);
    }
    llvm::Instruction* after = call.getNextNode();
    llvm::IRBuilder<> builder(after);
    if (step != nullptr) {
        llvm::Value* depth = word_at(builder, state, *words, depth_offset, "stxlib.depth.word");
        llvm::LoadInst* old = load_word(builder, state, depth, "stxlib.depth.back");
        store_word(builder, builder.CreateSub(old, step, "stxlib.depth.out"), depth);
    }
    if (plan.lock != LockAction::none) {
        llvm::Value* locks = word_at(builder, state, *words, locks_offset, "stxlib.locks.word");
        llvm::LoadInst* held = load_word(builder, state, locks, "stxlib.locks");
        llvm::Value* changed = nullptr;
        if (plan.lock == LockAction::acquire) {
            llvm::Value* taken = llvm::ConstantInt::get(state.word_type, 1U);
            if (plan.success != LockSuccess::always && !(*call.getType()).isVoidTy()) {
                llvm::Value* zero = llvm::Constant::getNullValue(call.getType());
                llvm::Value* succeeded = plan.success == LockSuccess::zero
                                             ? builder.CreateICmpEQ(&call, zero, "stxlib.locked")
                                             : builder.CreateICmpNE(&call, zero, "stxlib.locked");
                taken = builder.CreateZExt(succeeded, state.word_type, "stxlib.locked.count");
            }
            changed = builder.CreateAdd(held, taken, "stxlib.locks.in");
        } else {
            llvm::Value* any = builder.CreateICmpNE(held, llvm::ConstantInt::get(state.word_type, 0U),
                                                    "stxlib.locks.any");
            llvm::Value* down = builder.CreateZExt(any, state.word_type, "stxlib.locks.down");
            changed = builder.CreateSub(held, down, "stxlib.locks.out");
        }
        store_word(builder, changed, locks);
    }
    llvm::CallInst* plain = llvm::dyn_cast<llvm::CallInst>(&call);
    if (plain != nullptr) {
        (*plain).setTailCallKind(llvm::CallInst::TCK_None);
    }
    emit_poll(state, *words, *after);
}

[[nodiscard]] llvm::Value* strip_end(llvm::IRBuilder<>& builder, const StripPlan& plan, llvm::Value* current,
                                     const char* name) {
    llvm::Type* type = (*plan.induction).getType();
    llvm::Value* size = llvm::ConstantInt::get(type, plan.strip);
    llvm::Value* one = llvm::ConstantInt::get(type, 1U);
    llvm::Value* remaining = plan.increasing ? builder.CreateSub(plan.bound, current, "stxlib.strip.remaining")
                                             : builder.CreateSub(current, plan.bound, "stxlib.strip.remaining");
    llvm::Value* progress = builder.CreateICmp(plan.predicate, current, plan.bound, "stxlib.strip.progress");
    llvm::Value* far = builder.CreateICmpUGT(remaining, size, "stxlib.strip.far");
    llvm::Value* stepped = plan.increasing ? builder.CreateAdd(current, size, "stxlib.strip.stepped")
                                           : builder.CreateSub(current, size, "stxlib.strip.stepped");
    llvm::Value* single = plan.increasing ? builder.CreateAdd(current, one, "stxlib.strip.single")
                                          : builder.CreateSub(current, one, "stxlib.strip.single");
    llvm::Value* within = builder.CreateSelect(far, stepped, plan.bound, "stxlib.strip.within");
    llvm::Value* result = builder.CreateSelect(progress, within, single, name);
    return result;
}

// Strip-mines one loop: the latch continues while next != end (the strip's
// end, a header phi), and leaves to stxlib.strip.next, which asks the
// loop's own question; stxlib.strip.refill polls, sets the next strip's
// end and goes round again. The end lies between the strip's start and the
// bound in the loop's direction, so every value the strip passes is one
// the loop would have continued at, and the loop's own compare, not the
// strip's, decides where it leaves.
void emit_strip(ModuleState& state, llvm::Value& words, const StripPlan& given) {
    // The preheader as it is now: the COFF record prologue may have split
    // the entry block, which can be the preheader, since the plan was made.
    StripPlan plan = given;
    for (llvm::BasicBlock* predecessor : llvm::predecessors(plan.header)) {
        if (predecessor != plan.latch) {
            plan.preheader = predecessor;
        }
    }
    llvm::Function& function = *(*plan.header).getParent();
    llvm::Value* initial = (*plan.induction).getIncomingValueForBlock(plan.preheader);
    llvm::IRBuilder<> before_loop((*plan.preheader).getTerminator());
    llvm::Value* first = strip_end(before_loop, plan, initial, "stxlib.strip.first");
    llvm::BasicBlock* decide = llvm::BasicBlock::Create(state.context, "stxlib.strip.next", &function, plan.exit);
    llvm::BasicBlock* refill = llvm::BasicBlock::Create(state.context, "stxlib.strip.refill", &function, plan.exit);
    llvm::IRBuilder<> head(plan.header, (*plan.header).begin());
    llvm::PHINode* end = head.CreatePHI((*plan.induction).getType(), 3U, "stxlib.strip.end");
    llvm::IRBuilder<> latch(plan.branch);
    llvm::Value* inner = latch.CreateICmpNE(plan.next, end, "stxlib.strip.inner");
    (*plan.branch).setCondition(inner);
    (*plan.branch).setSuccessor(0U, plan.header);
    (*plan.branch).setSuccessor(1U, decide);
    llvm::IRBuilder<> asking(decide);
    if (plan.header_index == 0U) {
        asking.CreateCondBr(plan.compare, refill, plan.exit);
    } else {
        asking.CreateCondBr(plan.compare, plan.exit, refill);
    }
    llvm::IRBuilder<> filling(refill);
    llvm::Value* again = strip_end(filling, plan, plan.next, "stxlib.strip.again");
    filling.CreateBr(plan.header);
    for (llvm::PHINode& phi : (*plan.header).phis()) {
        if (&phi == end) {
            continue;
        }
        phi.addIncoming(phi.getIncomingValueForBlock(plan.latch), refill);
    }
    (*end).addIncoming(first, plan.preheader);
    (*end).addIncoming(end, plan.latch);
    (*end).addIncoming(again, refill);
    for (llvm::PHINode& phi : (*plan.exit).phis()) {
        phi.replaceIncomingBlockWith(plan.latch, decide);
    }
    emit_poll(state, words, *(*refill).begin());
}

// The record's address, computed once at the function's entry after its
// static allocas (managed_poll.hpp). ELF and Mach-O: the thread-local
// address of the shared record. COFF: the module's pointer, and a cold call
// that sets it on the thread's first use; the address is a phi after it.
[[nodiscard]] llvm::Instruction* emit_words(ModuleState& state, llvm::Function& function) {
    llvm::BasicBlock& entry = function.getEntryBlock();
    llvm::BasicBlock::iterator point = entry.getFirstInsertionPt();
    while (point != entry.end() && llvm::isa<llvm::AllocaInst>(*point)) {
        ++point;
    }
    llvm::IRBuilder<> builder(&entry, point);
    if (state.format != Format::coff) {
        llvm::Value* address = builder.CreateThreadLocalAddress(&words_global(state));
        (*address).setName("stxlib.words");
        return llvm::cast<llvm::Instruction>(address);
    }
    llvm::PointerType* pointer = llvm::PointerType::getUnqual(state.context);
    llvm::Value* slot = builder.CreateThreadLocalAddress(&words_at_global(state));
    (*slot).setName("stxlib.words.at.address");
    llvm::LoadInst* at = builder.CreateAlignedLoad(pointer, slot, llvm::Align(8U), "stxlib.words.at");
    llvm::Value* unset =
        builder.CreateICmpEQ(at, llvm::ConstantPointerNull::get(pointer), "stxlib.words.unset");
    llvm::Instruction* rest = (*llvm::cast<llvm::Instruction>(unset)).getNextNode();
    llvm::Instruction* cold = llvm::SplitBlockAndInsertIfThen(unset, (*rest).getIterator(), false, state.unlikely);
    llvm::IRBuilder<> resolving(cold);
    llvm::CallInst* got = resolving.CreateCall(&resolve_function(state), {}, "stxlib.words.got");
    (*got).addFnAttr(llvm::Attribute::Cold);
    (*got).setDoesNotThrow();
    llvm::BasicBlock* ready = (*rest).getParent();
    llvm::IRBuilder<> joining(ready, (*ready).begin());
    llvm::PHINode* words = joining.CreatePHI(pointer, 2U, "stxlib.words");
    (*words).addIncoming(at, &entry);
    (*words).addIncoming(got, (*cold).getParent());
    return words;
}

void mark(ModuleState& state, llvm::Function& function) {
    function.removeFnAttr(pending_attribute);
    function.addFnAttr(instrumented_attribute, "1");
    const llvm::StringRef section = function_section(state.format);
    if (!function.hasSection() && !section.empty()) {
        function.setSection(section);
    }
}

void instrument(ModuleState& state, llvm::Function& function, llvm::FunctionAnalysisManager& analyses) {
    FunctionPlan plan;
    {
        const llvm::LoopInfo& loops = analyses.getResult<llvm::LoopAnalysis>(function);
        llvm::ScalarEvolution& evolution = analyses.getResult<llvm::ScalarEvolutionAnalysis>(function);
        const llvm::CycleInfo& cycles = analyses.getResult<llvm::CycleAnalysis>(function);
        std::set<const llvm::Loop*> irreducible;
        plan_cycles(plan, cycles, loops, irreducible);
        plan_loops(plan, loops, evolution, irreducible);
    }
    bool leaf = true;
    for (llvm::BasicBlock& block : function) {
        for (llvm::Instruction& instruction : block) {
            llvm::CallBase* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            if (call == nullptr) {
                continue;
            }
            const CallPlan call_plan = plan_call(state, function, *call, leaf);
            if (call_plan.redirect != nullptr || call_plan.bracket != Bracket::none
                || call_plan.lock != LockAction::none) {
                plan.calls.push_back(call_plan);
            }
        }
    }
    plan.entry_poll = !leaf;
    bool needs_words = plan.entry_poll || !plan.strips.empty() || !plan.latch_polls.empty()
                       || !plan.cycle_headers.empty();
    for (const CallPlan& call_plan : plan.calls) {
        needs_words = needs_words || call_plan.bracket != Bracket::none || call_plan.lock != LockAction::none;
    }
    llvm::Instruction* words = nullptr;
    if (needs_words) {
        words = emit_words(state, function);
    }
    // Block-level changes first, while the blocks the plans name are whole;
    // every later change splits only below an instruction it names.
    for (const StripPlan& strip : plan.strips) {
        emit_strip(state, *words, strip);
    }
    for (llvm::Instruction* terminator : plan.latch_polls) {
        emit_poll(state, *words, *terminator);
    }
    for (llvm::BasicBlock* header : plan.cycle_headers) {
        const llvm::BasicBlock::iterator point = (*header).getFirstInsertionPt();
        if (point != (*header).end()) {
            emit_poll(state, *words, *point);
        }
    }
    for (const CallPlan& call_plan : plan.calls) {
        emit_call(state, words, call_plan);
    }
    if (plan.entry_poll) {
        // After the record's address: the COFF form's phi starts a block.
        if (llvm::isa<llvm::PHINode>(words)) {
            emit_poll(state, *words, *(*(*words).getParent()).getFirstInsertionPt());
        } else {
            emit_poll(state, *words, *(*words).getNextNode());
        }
    }
    mark(state, function);
}

// ---- registration -----------------------------------------------------------------

// The plugin form: every unit the plugin compiles is profiled.
void add_boundaries(llvm::ModulePassManager& passes, const llvm::OptimizationLevel level) {
    static_cast<void>(level);
    passes.addPass(BoundariesPass());
}

// The built-in form: only units given -managed-safepoints-enable.
void add_boundaries_when_enabled(llvm::ModulePassManager& passes, const llvm::OptimizationLevel level) {
    static_cast<void>(level);
    if (enable_option) {
        passes.addPass(BoundariesPass());
    }
}

// The end of a unit's pipeline, pre-link pipelines and ThinLTO's backend
// included. Under --managed-safepoints-lto=backend a pre-link pipeline
// leaves its tags for the backend.
void add_safepoints(llvm::ModulePassManager& passes, const llvm::OptimizationLevel level,
                    const llvm::ThinOrFullLTOPhase phase) {
    static_cast<void>(level);
    const bool pre_link =
        phase == llvm::ThinOrFullLTOPhase::ThinLTOPreLink || phase == llvm::ThinOrFullLTOPhase::FullLTOPreLink;
    if (pre_link && llvm::StringRef(lto_option) == "backend") {
        return;
    }
    passes.addPass(SafepointsPass());
}

void add_safepoints_after_lto(llvm::ModulePassManager& passes, const llvm::OptimizationLevel level) {
    static_cast<void>(level);
    passes.addPass(SafepointsPass());
}

// The built-in form joins a pipeline only under -managed-safepoints-enable,
// so a toolchain with the pass built in runs LLVM's stock pipelines when it
// is off.
void add_safepoints_when_enabled(llvm::ModulePassManager& passes, const llvm::OptimizationLevel level,
                                 const llvm::ThinOrFullLTOPhase phase) {
    if (enable_option) {
        add_safepoints(passes, level, phase);
    }
}

void add_safepoints_after_lto_when_enabled(llvm::ModulePassManager& passes, const llvm::OptimizationLevel level) {
    if (enable_option) {
        add_safepoints_after_lto(passes, level);
    }
}

bool parse_pipeline(llvm::StringRef name, llvm::ModulePassManager& passes,
                    llvm::ArrayRef<llvm::PassBuilder::PipelineElement> elements) {
    static_cast<void>(elements);
    if (name == "stxlib-managed-boundaries") {
        passes.addPass(BoundariesPass());
        return true;
    }
    if (name == "stxlib-managed-safepoints") {
        passes.addPass(SafepointsPass());
        return true;
    }
    return false;
}

} // namespace

llvm::PreservedAnalyses BoundariesPass::run(llvm::Module& module, llvm::ModuleAnalysisManager& analyses) {
    static_cast<void>(analyses);
    bool changed = false;
    // Not const: a const Constant's operands are const, and the annotated
    // function gets attributes.
    llvm::GlobalVariable* annotations = module.getNamedGlobal("llvm.global.annotations");
    llvm::ConstantArray* entries = nullptr;
    if (annotations != nullptr && (*annotations).hasInitializer()) {
        entries = llvm::dyn_cast<llvm::ConstantArray>((*annotations).getInitializer());
    }
    const unsigned count = entries == nullptr ? 0U : (*entries).getNumOperands();
    for (unsigned index = 0U; index < count; ++index) {
        llvm::ConstantStruct* entry = llvm::dyn_cast<llvm::ConstantStruct>((*entries).getOperand(index));
        if (entry == nullptr || (*entry).getNumOperands() < 2U) {
            continue;
        }
        llvm::Function* function = llvm::dyn_cast<llvm::Function>((*(*entry).getOperand(0U)).stripPointerCasts());
        const llvm::GlobalVariable* text =
            llvm::dyn_cast<llvm::GlobalVariable>((*(*entry).getOperand(1U)).stripPointerCasts());
        if (function == nullptr || text == nullptr || !(*text).hasInitializer()) {
            continue;
        }
        const llvm::ConstantDataArray* data = llvm::dyn_cast<llvm::ConstantDataArray>((*text).getInitializer());
        if (data == nullptr || !(*data).isCString() || (*data).getAsCString() != boundary_annotation) {
            continue;
        }
        (*function).addFnAttr(boundary_attribute);
        (*function).removeFnAttr(llvm::Attribute::AlwaysInline);
        (*function).addFnAttr(llvm::Attribute::NoInline);
        changed = true;
    }
    // The unit is profiled: every definition it owns waits for
    // SafepointsPass.
    for (llvm::Function& function : module) {
        if (function.isDeclaration() || function.hasFnAttribute(boundary_attribute)
            || function.hasFnAttribute(instrumented_attribute) || function.hasFnAttribute(pending_attribute)) {
            continue;
        }
        function.addFnAttr(pending_attribute);
        changed = true;
    }
    return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
}

llvm::PreservedAnalyses SafepointsPass::run(llvm::Module& module, llvm::ModuleAnalysisManager& analyses) {
    llvm::FunctionAnalysisManager& functions =
        analyses.getResult<llvm::FunctionAnalysisManagerModuleProxy>(module).getManager();
    llvm::LLVMContext& context = module.getContext();
    ModuleState state{module,
                      context,
                      format_of(module),
                      llvm::Type::getInt8Ty(context),
                      llvm::Type::getInt32Ty(context),
                      module.getDataLayout().getIntPtrType(context),
                      llvm::MDBuilder(context).createBranchWeights(1U, (1U << 20U) - 1U),
                      nullptr,
                      nullptr,
                      nullptr,
                      nullptr,
                      false,
                      {},
                      {},
                      nullptr,
                      nullptr};
    for (llvm::Function& function : module) {
        if (instrumentable(function)) {
            state.worklist.push_back(&function);
        }
    }
    // Clones join the list as their callers are planned.
    bool changed = false;
    for (std::size_t index = 0U; index < state.worklist.size(); ++index) {
        llvm::Function& function = *state.worklist[index];
        if (!instrumentable(function)) {
            continue;
        }
        instrument(state, function, functions);
        functions.invalidate(function, llvm::PreservedAnalyses::none());
        changed = true;
    }
    // A tag left (a linkonce original whose callers now reach its copy, a
    // function the pass may not instrument) is dropped, so no later run
    // takes it for pending.
    for (llvm::Function& function : module) {
        if (function.hasFnAttribute(pending_attribute)) {
            function.removeFnAttr(pending_attribute);
            changed = true;
        }
    }
    return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
}

void register_passes(llvm::PassBuilder& builder, const Form form) {
    if (form == Form::plugin) {
        builder.registerPipelineStartEPCallback(&add_boundaries);
        builder.registerOptimizerLastEPCallback(&add_safepoints);
        builder.registerFullLinkTimeOptimizationLastEPCallback(&add_safepoints_after_lto);
    } else {
        builder.registerPipelineStartEPCallback(&add_boundaries_when_enabled);
        builder.registerOptimizerLastEPCallback(&add_safepoints_when_enabled);
        builder.registerFullLinkTimeOptimizationLastEPCallback(&add_safepoints_after_lto_when_enabled);
    }
    builder.registerPipelineParsingCallback(&parse_pipeline);
    // A printed pipeline (-print-pipeline-passes) names the passes as
    // -passes= parses them.
    llvm::PassInstrumentationCallbacks* callbacks = builder.getPassInstrumentationCallbacks();
    if (callbacks != nullptr) {
        (*callbacks).addClassToPassName(BoundariesPass::name(), "stxlib-managed-boundaries");
        (*callbacks).addClassToPassName(SafepointsPass::name(), "stxlib-managed-safepoints");
    }
}

} // namespace stxlib_managed
