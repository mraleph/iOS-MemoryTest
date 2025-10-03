//
//  jit_test.cc
//  MemoryTest
//
//  Created by Slava Egorov on 19/06/2025.
//

#include "utils_macos.hpp"

#include <dispatch/dispatch.h>
#include <dispatch/source.h>

#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_init.h>
#include <mach/mach_port.h>
#include <mach/thread_act.h>
#include <mach/vm_map.h>
#include <sys/mman.h>

#include <cstddef>
#include <cstdio>
#include <tuple>
#include <memory>
#include <vector>


namespace dart {

namespace CPU {
void FlushICache(void* start, size_t size) {
    sys_icache_invalidate(start, size);
}
}

namespace {
// The function NOTIFY_DEBUGGER_ABOUT_RX_PAGES is a hook point for the debugger.
//
// We expect that LLBD is configured to intercept calls to this function and
// takes care of writing into all pages covered by [base, base+size) address
// range.
//
// For example, you can define the following Python helper script:
//
// ```python
// # rx_helper.py
// import lldb
//
// def handle_new_rx_page(frame: lldb.SBFrame, bp_loc, extra_args, intern_dict):
//     """Intercept NOTIFY_DEBUGGER_ABOUT_RX_PAGES and touch the pages."""
//     base = frame.register["x0"].GetValueAsAddress()
//     page_len = frame.register["x1"].GetValueAsUnsigned()

//     # Note: NOTIFY_DEBUGGER_ABOUT_RX_PAGES will check contents of the
//     # first page to see if handled it correctly. This makes diagnosing
//     # misconfiguration (e.g. missing breakpoint) easier.
//     data = bytearray(page_len)
//     data[0:8] = b'IHELPED!';

//     error = lldb.SBError()
//     frame.GetThread().GetProcess().WriteMemory(base, data, error)
//     if not error.Success():
//         print(f'Failed to write into {base}[+{page_len}]', error)
//         return
//
// def __lldb_init_module(debugger: lldb.SBDebugger, _):
//     target = debugger.GetDummyTarget()
//     # Caveat: must use BreakpointCreateByRegEx here and not
//     # BreakpointCreateByName. For some reasons callback function does not
//     # get carried over from dummy target for the later.
//     bp = target.bpCreateByRegex("^NOTIFY_DEBUGGER_ABOUT_RX_PAGES$")
//     bp.SetScriptCallbackFunction('{}.handle_new_rx_page'.format(__name__))
//     bp.SetAutoContinue(True)
//     print("-- LLDB integration loaded --")
// ```
//
// Which is then imported into LLDB via `.lldbinit` script:
//
// ```
// # .lldbinit
// command script import --relative-to-command-file rx_helper.py
// ```
//
// XCode allows configuring custom LLDB Init Files: see Product -> Scheme ->
// Run -> Info -> LLDB Init File, you can use `$(SRCROOT)/...` to place LLDB
// script inside project directory itself.
//
__attribute__((noinline)) __attribute__((visibility("default")))
extern "C" void NOTIFY_DEBUGGER_ABOUT_RX_PAGES(void* base, size_t size) {
    // Note: need this to prevent LLVM from optimizing it away even with
    // noinline.
    asm volatile("" ::"r"(base), "r"(size) : "memory");
}

extern "C" void* ASK_DEBUGGER_TO_ALLOCATE_PAGE(size_t size);

/*
__attribute__((noinline)) __attribute__((visibility("default")))
extern "C" void* ASK_DEBUGGER_TO_ALLOCATE_PAGE(size_t size) {
    // Note: need this to prevent LLVM from optimizing it away even with
    // noinline.
    asm volatile("" :"=r"(size): : "memory");
    return reinterpret_cast<void*>(size);
}*/

// Handler for EXC_BAD_ACCESS which resumes the thread at the caller of the
// function (sets PC = LR and R0 = kExceptionalReturnValue). This exception
// handler is used to check if we can successfully create executable code
// dynamically: see |CheckIfRXWorks| below.
//
// Note: the handler is using Mach kernel APIs for exception handling instead
// of POSIX signals because using Mach APIs allows to intercept EXC_BAD_ACCESS
// before it stops the debugger.
class ScopedExcBadAccessHandler {
public:
    static constexpr int32_t kExceptionalReturnValue = 0xDEADDEAD;
    
    ScopedExcBadAccessHandler() {
        mach_port_options_t options;
        memset(&options, 0, sizeof(options));
        options.flags = MPO_INSERT_SEND_RIGHT;
        
        mach_port_t exception_port = MACH_PORT_NULL;
        kern_return_t kr =
        mach_port_construct(mach_task_self(), &options, 0, &exception_port);
        RELEASE_ASSERT(kr == KERN_SUCCESS);
        
        dispatch_source_t source = source_ =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, exception_port,
                               0, DISPATCH_TARGET_QUEUE_DEFAULT);
        RELEASE_ASSERT(source);
        
        // Process exceptions: ProcessMachExceptionRaiseStateMessage decodes
        // the message and forwards it to IgnoreExceptionAndReturnToCaller.
        dispatch_source_set_event_handler(source, ^{
            constexpr mach_msg_size_t kMaxMessageSize = 5 * KB;
            mach_msg_server_once(ProcessMachExceptionRaiseStateMessage,
                                 kMaxMessageSize, exception_port,
                                 MACH_MSG_TIMEOUT_NONE);
        });
        
        // When this handler is no longer needed destroy the port.
        dispatch_source_set_cancel_handler(source, ^{
            mach_port_deallocate(mach_task_self(), exception_port);
            // Note: don't capture this because it will be invalid by the time
            // cancelation handler is called.
            dispatch_release(source);
        });
        
        dispatch_resume(source);
        
        old_mask_count_ = 1;  // We expect at most one old handler.
        kern_return_t result = thread_swap_exception_ports(
                                                           mach_thread_self(), EXC_MASK_BAD_ACCESS, exception_port,
                                                           MACH_EXCEPTION_CODES | EXCEPTION_STATE, MACHINE_THREAD_STATE,
                                                           &old_exception_mask_, &old_mask_count_, &old_handler_, &old_behavior_,
                                                           &old_flavor_);
        RELEASE_ASSERT(result == KERN_SUCCESS);
        RELEASE_ASSERT(old_mask_count_ == 1);
    }
    
    ~ScopedExcBadAccessHandler() {
        kern_return_t result =
        thread_set_exception_ports(mach_thread_self(), old_exception_mask_,
                                   old_handler_, old_behavior_, old_flavor_);
        RELEASE_ASSERT(result == KERN_SUCCESS);
        dispatch_source_cancel(source_);
    }
    
private:
    // This exception handler simply ignores the EXC_BAD_ACCESS and
    // makes the thread continue at the caller frame by setting PC to LR and
    // X0 to a special signal value.
    //
    // The signature of this handler matches |catch_exception_raise_state|.
    //
    // See https://developer.apple.com/documentation/kernel/1537255-catch_exception_raise_state
    static kern_return_t IgnoreExceptionAndReturnToCaller(
                                                          mach_port_t exception_port,
                                                          exception_type_t exception,
                                                          const mach_exception_data_t code,
                                                          mach_msg_type_number_t code_count,
                                                          int* flavor,
                                                          const thread_state_t old_state,
                                                          mach_msg_type_number_t old_state_count,
                                                          thread_state_t new_state,
                                                          mach_msg_type_number_t* new_state_count) {
        // Copy old_state into new_state.
        memmove(new_state, old_state, sizeof(*old_state) * old_state_count);
        *new_state_count = old_state_count;
        
        // Update X0 and PC so that we can successfully resume execution.
        auto arm_new_state =
        reinterpret_cast<arm_unified_thread_state_t*>(new_state);
        arm_new_state->ts_64.__x[0] = kExceptionalReturnValue;
        arm_new_state->ts_64.__pc = arm_new_state->ts_64.__lr;
        return KERN_SUCCESS;
    }
    
    // The code in |ProcessMachExceptionRaiseStateMessage| and corresponding
    // structure definitions are based on output of the mig
    // (Mach Interface Generator, see |man mig|) applied to mach/mach_exc.defs.
    //
    // Including mig output directly is undesirable because it relies on
    // linking to exception handling routines by name (e.g. it expects
    // special symbols like mach_catch_exception_raise_state,
    // mach_catch_exception_raise_state_identity, to be defined). This might
    // make Dart VM harder to embed - as some other part of the code base might
    // want to use mig generated exception handling code and already define
    // this symbols.
    //
    // Thus we rewrite that code dropping all irrelevant bits and making the
    // code more readable.
    //
    // Request message for mach_exception_raise_state has two variadic arrays
    // inside, so we split it into two chunks each ending with a corresponding
    // variadic array.
#define TRAILING_ARRAY(Type, name, count, max_count)                           \
Type* name() { return reinterpret_cast<Type*>(this + 1); }                   \
bool IsValid() const { return count <= max_count; }                          \
mach_msg_size_t Size() const { return sizeof(*this) + sizeof(Type) * count; }
    
    // A helper method for parsing a message which contains variadic arrays
    // inside. Such message is split into separate chunks each ending with
    // a trailing array.
    template <typename... Ts>
    static std::tuple<bool, Ts*...> ParseMessage(mach_msg_header_t* header) {
        uword current = reinterpret_cast<uword>(header);
        mach_msg_size_t remaining = header->msgh_size;
        const uword message_end = current + remaining;
        
        std::tuple<bool, Ts*...> result{
            true, [&current, &remaining]() -> Ts* {
                if (remaining >= sizeof(Ts)) {
                    Ts* chunk = reinterpret_cast<Ts*>(current);
                    const auto chunk_size = chunk->Size();
                    if (chunk->IsValid() && chunk_size <= remaining) {
                        current += chunk_size;
                        remaining -= chunk_size;
                        return chunk;
                    }
                }
                
                // Once an error is encountered shortcut the rest of the parsing
                // by setting number of remaining bytes to 0.
                remaining = 0;
                current = 0;
                return nullptr;
            }()...};
        
        // If we did not fully parse the message - we have either failed or
        // we have unparsed bytes. Either case is an error.
        if (current != message_end) {
            return {false, static_cast<Ts*>(nullptr)...};
        }
        return result;
    }
    
#pragma pack(push, 4)
    static constexpr natural_t kMaxCodeCount = 2;
    static constexpr natural_t kMaxStateCount = 1296;
    
    struct RequestChunk0 {
        mach_msg_header_t Head;
        NDR_record_t NDR;
        exception_type_t exception;
        mach_msg_type_number_t code_count;  // <= kMaxCodeCount
        TRAILING_ARRAY(int64_t, code, code_count, kMaxCodeCount);
    };
    
    struct RequestChunk1 {
        int flavor;
        mach_msg_type_number_t old_state_count;  // <= kMaxStateCount
        TRAILING_ARRAY(natural_t, old_state, old_state_count, kMaxStateCount);
    };
    
    struct Reply {
        mach_msg_header_t Head;
        NDR_record_t NDR;
        kern_return_t RetCode;
        int flavor;
        mach_msg_type_number_t new_state_count;
        TRAILING_ARRAY(natural_t, new_state, new_state_count, kMaxStateCount);
    };
#pragma pack(pop)
    
    static boolean_t ReplyWithError(mach_msg_header_t* reply_header,
                                    kern_return_t code) {
        auto reply = reinterpret_cast<mig_reply_error_t*>(reply_header);
        reply->RetCode = code;
        reply->NDR = NDR_record;
        return FALSE;
    }
    
    static boolean_t ProcessMachExceptionRaiseStateMessage(
                                                           mach_msg_header_t* request_header,
                                                           mach_msg_header_t* reply_header) {
        reply_header->msgh_bits =
        MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(request_header->msgh_bits), 0);
        reply_header->msgh_remote_port = request_header->msgh_remote_port;
        // Minimal size: will update later if success.
        reply_header->msgh_size =
        static_cast<mach_msg_size_t>(sizeof(mig_reply_error_t));
        reply_header->msgh_local_port = MACH_PORT_NULL;
        reply_header->msgh_id = request_header->msgh_id + 100;
        reply_header->msgh_reserved = 0;
        
        if (request_header->msgh_id != 2406) {
            return ReplyWithError(reply_header, MIG_BAD_ID);
        }
        
        if (request_header->msgh_bits & MACH_MSGH_BITS_COMPLEX) {
            return ReplyWithError(reply_header, MIG_BAD_ARGUMENTS);
        }
        
        auto [ok, req0, req1] =
        ParseMessage<RequestChunk0, RequestChunk1>(request_header);
        if (!ok) {
            return ReplyWithError(reply_header, MIG_BAD_ARGUMENTS);
        }
        
        auto reply = reinterpret_cast<Reply*>(reply_header);
        reply->new_state_count = kMaxStateCount;
        reply->RetCode = IgnoreExceptionAndReturnToCaller(
                                                          request_header->msgh_local_port, req0->exception, req0->code(),
                                                          req0->code_count, &req1->flavor, req1->old_state(),
                                                          req1->old_state_count, reply->new_state(), &reply->new_state_count);
        if (reply->RetCode != KERN_SUCCESS) {
            return ReplyWithError(reply_header, reply->RetCode);
        }
        
        reply->NDR = NDR_record;
        reply->flavor = req1->flavor;
        reply->Head.msgh_size = reply->Size();
        return TRUE;
    }
    
    dispatch_source_t source_ = nullptr;
    
    // Old exception handler (e.g. one installed by the debugger or some
    // other library).
    natural_t old_mask_count_ = 0;
    exception_mask_t old_exception_mask_ = 0;
    mach_port_t old_handler_ = MACH_PORT_NULL;
    exception_behavior_t old_behavior_ = 0;
    thread_state_flavor_t old_flavor_ = 0;
};

#if 0
// Check if we can generate machine code dynamically by creating a small
// function in memory and then trying to execute it.
//
// Returns true if that was successful.
//
// Note: we use Syslog::PrintErr below instead of OS::PrintErr to send
// output to the same location where FATAL message would be reported to if any.
bool CheckIfRXWorks() {
    // Try creating executable VirtualMemory.
    std::unique_ptr<VirtualMemory> mem{
        VirtualMemory::Allocate(VirtualMemory::PageSize(), /*is_executable=*/true,
                                /*is_compressed=*/false, /*name=*/nullptr)};
    if (mem == nullptr) {
        Syslog::PrintErr("Failed to map a test RX page");
        return false;
    }
    
    // Freshly created virtual memory should have signs of debugger script
    // working. See the comment above for the example of an LLDB script.
    const bool debugger_script_loaded =
    memcmp(mem->address(), "IHELPED!", 8) == 0;
    
    // Flip memory to RW write a simple function that computes a 32-bit integer
    // square and then flip protection back to R/RX.
    mem->Protect(VirtualMemory::kReadWrite);
    constexpr uint32_t kSquareFunctionCode[] = {
        0x1b007c00,  // mul w0, w0, w0
        0xd65f03c0   // ret
    };
    memmove(mem->address(), kSquareFunctionCode, sizeof(kSquareFunctionCode));
    mem->Protect(VirtualMemory::ShouldDualMapExecutablePages()
                 ? VirtualMemory::kReadOnly
                 : VirtualMemory::kReadExecute);
    
    // Get executable entry point and check that write have succeeded.
    const uword entry_point = mem->start() + mem->OffsetToExecutableAlias();
    if (memcmp(reinterpret_cast<void*>(entry_point), kSquareFunctionCode,
               sizeof(kSquareFunctionCode)) != 0) {
        PrintErr("Failed to write executable code: code mismatch");
        return false;
    }
    CPU::FlushICache(entry_point, sizeof(kSquareFunctionCode));
    
    constexpr int32_t kInput = 11;
    constexpr int32_t kExpectedOutput = kInput * kInput;
    
    // Invoke square function and catch any potential EXC_BAD_ACCESS.
    int32_t result = 0;
    {
        ScopedExcBadAccessHandler exception_handler;
        auto square = reinterpret_cast<int32_t (*)(int32_t)>(entry_point);
        result = square(kInput);
    }
    
    // Validate that the code we have generated produced expected result.
    if (result != kExpectedOutput) {
        PrintErr(
                         "Failed to execute code (error: %s, debugger assist: %s)\n",
                         result == ScopedExcBadAccessHandler::kExceptionalReturnValue
                         ? "EXC_BAD_ACCESS"
                         : "unknown",
                         debugger_script_loaded ? "ok" : "not detected");
        return false;
    }
    
    return true;
}
#endif

constexpr size_t kPageSize = 16 * KB;

constexpr uint32_t kSquareCode[] = {
    0x1b007c00,  // mul w0, w0, w0
    0xd65f03c0   // ret
};

constexpr uint32_t kMulBy4Code[2] = {
    0x531e7400,  // lsl w0, w0, 2
    0xd65f03c0    // ret
};

const int kNumSamples = 2;
const struct {
    const char* name;
    const uint32_t* code;
    size_t code_size;
    int32_t arg;
    int32_t expected;
} kCodeSamples[kNumSamples] = {
    {"square", kSquareCode, sizeof(kSquareCode), 11, 121},
    {"mul(4)", kMulBy4Code, sizeof(kMulBy4Code), 20, 80},
};

constexpr intptr_t kNumCopies = 100;

bool Protect(void* page, int size, int prot, bool verbose) {
    if (mprotect(page, size, prot) != 0) {
        char errbuf[256];
        strerror_r(errno, errbuf, 256);
        if (verbose) {
            PrintErr("mprotect(%p, %s%s%s) failed: %s\n", page, (prot & PROT_READ) ? "R" : "", (prot & PROT_WRITE) ? "W" : "", (prot & PROT_EXEC) ? "X" : "", errbuf);
        }
        return false;
    }
    return true;
}

bool FillWithCode(uint8_t* page, const uint32_t* code, size_t code_size, bool verbose) {
    size_t limit = code_size * kNumCopies;
    for (int offset = 0; offset < limit; offset += code_size) {
        if (!Protect(page, kPageSize, PROT_READ | PROT_WRITE, verbose)) {
            if (verbose) {
                PrintErr("failed on iteration %d\n", offset / code_size);
            }
            return false;
        }

        memmove(page + offset, code, code_size);
        CPU::FlushICache(page+offset, code_size);

        if (!Protect(page, kPageSize, PROT_READ, verbose)) {
            if (verbose) {
                PrintErr("failed on iteration %d\n", offset / code_size);
            }
            return false;
        }
    }
    return true;
}

int32_t InvokeGeneratedCode(uint8_t* entry_point, int32_t arg) {
    return reinterpret_cast<int32_t (*)(int32_t)>(entry_point)(arg);
}

bool TestCode(uint8_t* page, size_t code_size, int32_t arg, int32_t expected, bool verbose) {
    size_t limit = code_size * kNumCopies;
    for (int offset = 0; offset < limit; offset += code_size) {
        const auto result = InvokeGeneratedCode(page + code_size, arg);
        if (result == ScopedExcBadAccessHandler::kExceptionalReturnValue) {
            if (verbose) {
                PrintErr("failed to invoke @%d (arg %d): EXC_BAD_ACCESS\n", offset, arg);
            }
            return false;
        } else if (result != expected) {
            if (verbose) {
                PrintErr("failed to invoke @%d (arg %d): unknown error %d\n", offset, arg, result);
            }
            return false;
        }
    }
    PrintErr("all invocations succeeded\n");
    return true;
}

struct PageDeleter {
    PageDeleter(void* page, intptr_t size) : page(page), size(size) {}
    
    ~PageDeleter() {
        if (page != nullptr) {
            munmap(page, size);
        }
    }
    
    void* page;
    intptr_t size;
};

const char* FormatProt(int prot) {
    static char buf[4];
    snprintf(buf, sizeof(buf), "%s%s%s", (prot & PROT_READ) ? "R" : "", (prot & PROT_WRITE) ? "W" : "", (prot & PROT_EXEC) ? "X" : "");
    return buf;
}

struct TestParams {
    int initial_prot;
    bool dual_map;
    bool try_debugger_assist;
    bool try_debugger_alloc = false;
    bool verbose = true;
    int num_pages = 1;
    size_t offset = 0;
};

std::tuple<bool, int64_t, int64_t> DirectRwToRxFlip(const TestParams&& params) {
    const auto start = std::chrono::steady_clock::now();
    
    const auto allocation_size = kPageSize * params.num_pages;
    
    if (params.verbose) {
        PrintErr("\n# Testing JIT (initial prot = %s, dual map = %s, debugger assist = %s)\n",               FormatProt(params.initial_prot),
                 params.dual_map ? "yes" : "no",
                 params.try_debugger_assist ? "yes" : "no");
    }
    

    uint8_t *rx_page = nullptr;
    
    if (params.try_debugger_alloc) {
        rx_page = (uint8_t*)ASK_DEBUGGER_TO_ALLOCATE_PAGE(allocation_size);
    } else {
        rx_page = (uint8_t*)mmap(NULL,
                                 allocation_size,
                                 params.initial_prot,
                                 MAP_ANON | MAP_PRIVATE,
                                 -1,
                                 0);
    }
    if (rx_page == nullptr) {
        if (params.verbose) {
            PrintErr("mmap(%s) returned nullptr\n", FormatProt(params.initial_prot));
        }
        return {false, 0, 0};
    }
    if (params.verbose) {
        PrintErr("mmap(%s) => %p\n", FormatProt(params.initial_prot), rx_page);
    }

    auto rw_page = rx_page;
    if (params.dual_map) {
        vm_address_t mapping = 0;
        vm_prot_t cur_prot, max_prot;

        kern_return_t ret = vm_remap(mach_task_self(), &mapping, allocation_size, /*mask=*/0,
                                     VM_FLAGS_ANYWHERE, mach_task_self(), reinterpret_cast<vm_address_t>(rx_page),
                                     /*copy=*/FALSE, &cur_prot, &max_prot, VM_INHERIT_NONE);
        if (ret != KERN_SUCCESS) {
            if (params.verbose) {
                PrintErr("vm_remap(%p) returned %d\n", rx_page, ret);
            }
            return {false, 0, 0};
        }
        rw_page = reinterpret_cast<uint8_t*>(mapping);
    }
    
    const PageDeleter deleter1(rx_page, allocation_size);
    const PageDeleter deleter2(rx_page != rw_page ? rw_page : nullptr, allocation_size);
    
    const auto notify_start = std::chrono::steady_clock::now();
    if (params.try_debugger_assist) {
        NOTIFY_DEBUGGER_ABOUT_RX_PAGES(rx_page, kPageSize * params.num_pages);
    }
    const auto notify_end = std::chrono::steady_clock::now();
    const auto end = std::chrono::steady_clock::now();
    const auto notify_took_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(notify_end - notify_start).count();
    const auto total_took_ns =std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
    if (params.verbose) {
        PrintErr("notify(%d kB): %lld ns\n", allocation_size / 1024, notify_took_ns);
        PrintErr("mapping(%d kB): %lld ns\n", allocation_size / 1024, total_took_ns);
    }
    
    if (params.verbose) {
        PrintErr("RW page: %p, RX page: %p\n", rw_page, rx_page);
    }
    
    for (auto& sample : kCodeSamples) {
        if (!FillWithCode(rw_page + params.offset, sample.code, sample.code_size, params.verbose)) {
            if (params.verbose) {
                PrintErr("failed to fill with code (%s)\n", sample.name);
            }
            return {false, 0, 0};
        } else {
            if (params.verbose) {
                PrintErr("page filled with code (%s)\n", sample.name);
            }
        }
        if (!params.dual_map && !Protect(rx_page + params.offset, kPageSize, PROT_READ|PROT_EXEC, params.verbose)) {
            return {false, 0, 0};
        }
        if (params.verbose) {
            PrintErr("trying to invoke %s(%d)\n", sample.name, sample.arg);
        }
        if (!TestCode(rx_page + params.offset, sample.code_size, sample.arg, sample.expected, params.verbose)) {
            return {false, 0, 0};
        }
    }
    
    if (params.verbose) {
        PrintErr("... SUCCESS\n");
    }
    return {true, total_took_ns, notify_took_ns};
}

void TestSuperPage() {
    void *p = mmap(nullptr, 2 * 1024 * 1024,
                   PROT_READ | PROT_WRITE,
                   MAP_ANON | MAP_FIXED | MAP_PRIVATE,
                   VM_FLAGS_SUPERPAGE_SIZE_ANY, 0);
    printf("super_page = %p\n", p);
}

}  // namespace

extern "C" void RunJitTest() {
    // TestSuperPage();
    
    // DirectRwToRxFlip();
    
    PrintErr("Starting JIT test (OS: %d, >= iOS 18.4: %s, >= iOS 26.x: %s)\n", internal::DarwinVersion(), IsAtLeastIOS18_4() ? "yes" : "no", IsAtLeastIOS26_0() ? "yes" : "no");
    std::vector<bool> results;

    ScopedExcBadAccessHandler handler;
    for (auto dual_map : {false, true}) {
        for (auto initial_prot : {PROT_READ, PROT_READ|PROT_WRITE, PROT_READ|PROT_EXEC}) {
            for (auto debugger_assist : {false, true}) {
                const auto [success, total_took_ns, notify_took_ns] = DirectRwToRxFlip({
                    .initial_prot = initial_prot,
                    .dual_map = dual_map,
                    .try_debugger_assist = debugger_assist,
                    .try_debugger_alloc = false,
                    .verbose = true,
                    .num_pages = 512 / 16,
                    .offset = kPageSize
                });
                results.push_back(success);
            }
        }
    }
    
    int i = 0;
    for (auto dual_map : {false, true}) {
        for (auto initial_prot : {PROT_READ, PROT_READ|PROT_WRITE, PROT_READ|PROT_EXEC}) {
            for (auto debugger_assist : {false, true}) {
                PrintErr("[%s%s%s]: %s\n", dual_map ? "DUAL " : "", FormatProt(initial_prot), debugger_assist ? " +DBG" : "", results[i] ? "OK" : "FAIL");
                i++;
            }
        }
    }
    
    auto format_time = [](int64_t time_ns) -> std::pair<double, const char*> {
        if (time_ns > 1000 * 1000 * 1000) {
            return {static_cast<double>(time_ns) / (1000*1000*1000), "s"};
        } else if (time_ns > 1000 * 1000) {
            return {static_cast<double>(time_ns) / (1000*1000), "ms"};
        } else if (time_ns > 1000) {
            return {static_cast<double>(time_ns) / (1000), "us"};
        } else {
            return {static_cast<double>(time_ns), "ns"};
        }
    };
    
    if (false) {
        // Now do benchmarks of how long it takes to
        for (int num_pages = 1; num_pages <= (4 * 1024 * 1024) / kPageSize; num_pages *= 2) {
            const auto [success, total_took_ns, notify_took_ns] = DirectRwToRxFlip({
                .initial_prot = PROT_READ|PROT_EXEC,
                .dual_map = true,
                .try_debugger_assist = true,
                .verbose = false,
                .num_pages = num_pages
            });
            if (!success) abort();
            int64_t size = num_pages * kPageSize;
            const char* suffix = "MB";
            if (size > 1024 * 1024) {
                size /= 1024 * 1024;
                suffix = "MB";
            } else {
                size /= 1024;
                suffix = "KB";
            }
            
            const auto [total_took, total_took_suffix] = format_time(total_took_ns);
            const auto [notify_took, notify_took_suffix] = format_time(notify_took_ns);
            
            PrintErr("%d%s,%.2f%s\n", size, suffix, notify_took, notify_took_suffix);
        }
    }
}

}  // namespace dart
