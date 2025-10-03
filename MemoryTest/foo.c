#if 0
#include "foo.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <mach/mach_traps.h>
#include <mach/vm_map.h>
#include <libkern/OSCacheControl.h>
#include <sys/utsname.h>
#include <pthread.h>
#include <dispatch/dispatch.h>



__attribute__((noinline))
__attribute__((visibility("default")))
void NOTIFY_DEBUGGER_ABOUT_RX_PAGES(void* base, size_t size) {
  // Note: need this to prevent LLVM from optimizing it away even with
  // noinline.
  asm volatile("" ::"r"(base), "r"(size) : "memory");
}

extern void InstallExceptionHandler(void);

/*
__attribute__((visibility("default")))
void* DEBUGGER_RESULT = MAP_FAILED;

__attribute__((noinline))
__attribute__((visibility("default")))
void* ASK_DEBUGGER_TO_ALLOCATE_PAGE(size_t size) {
  asm volatile("" :: "r"(size) : "memory");
  return DEBUGGER_RESULT;
}*/

uint64_t AbsoluteTimeToNs(uint64_t time) {
    static mach_timebase_info_data_t timebase = {0, 0};
    if (timebase.denom == 0) {
        mach_timebase_info(&timebase);
    }
    return (time * timebase.numer) / timebase.denom;
}

void PrintTime(const char* what, uint64_t time) {
    uint64_t time_ns = AbsoluteTimeToNs(time);

    double time_value = time_ns;
    const char* unit = "ns";
    if (time_ns > 1000000) {
        time_value /= 1000000;
        unit = "ms";
    } else if (time_ns > 1000) {
        time_value /= 1000;
        unit = "us";
    }

    printf("%s: %.2f %s\n", what, time_value, unit);
}

// Extracts the version of the running kernel from utsname.release.
boolean_t GetDarwinKernelVersionFromUname(int32_t* kernel_major_version,
                                     int32_t* kernel_minor_version) {
  // uname is implemented as a simple series of sysctl system calls to
  // obtain the relevant data from the kernel. The data is
  // compiled right into the kernel, so no threads or blocking or other
  // funny business is necessary.

  struct utsname uname_info;
  if (uname(&uname_info) != 0) {
    printf("GetDarwinKernelVersionFromUname: uname failed");
    return FALSE;
  }

  if (strcmp(uname_info.sysname, "Darwin") != 0) {
    printf(
        "GetDarwinKernelVersionFromUname: unexpected uname"
        " sysname '%s'",
        uname_info.sysname);
    return FALSE;
  }

  *kernel_major_version = 0;
  *kernel_minor_version = 0;
  char* dot = strchr(uname_info.release, '.');
  if (dot != NULL && dot != uname_info.release) {
    char* end_ptr = NULL;
    *kernel_major_version = (int32_t)strtol(uname_info.release, &end_ptr, 10);
    if (end_ptr == dot) {  // Expected to parse until `.`
      char* minor_start = dot + 1;
      *kernel_minor_version = (int32_t)strtol(minor_start, &end_ptr, 10);
      if (end_ptr != minor_start) {
        return TRUE;
      }
    }
  }

  printf(
      "GetDarwinKernelVersionFromUname: "
      " could not parse uname release '%s'",
      uname_info.release);
  return FALSE;
}

int32_t DarwinVersionInternal(void) {
  int32_t kernel_major_version;
  int32_t kernel_minor_version;
  if (!GetDarwinKernelVersionFromUname(&kernel_major_version,
                                       &kernel_minor_version)) {
    return 0;
  }

  int32_t major_version = 0;
  int32_t minor_version = 0;

#if 1 || defined(DART_HOST_OS_IOS)
  if (kernel_major_version >= 25) {
    // Starting from iOS 26 kernel versions are 1 behind OS version.
    major_version = kernel_major_version + 1;
  } else {
    // We do not expect to run on version of iOS <12.0 so we can assume that
    // kernel version is off by 6 from iOS version (e.g. kernel 18.0 is iOS 12.0).
    // This only holds starting from iOS 4.0.
    major_version = kernel_major_version - 6;
  }
  if (major_version >= 15) {
    // After iOS 15 minor version of kernel is the same as minor version of
    // the iOS release. Before iOS 15 these numbers were not in sync. However
    // We do not expect to check minor version numbers for older iOS
    // releases so we just keep it at 0 for them.
    minor_version = kernel_minor_version;
  }

  const int32_t field_multiplier = 100;
#else
  if (kernel_major_version < 20) {
    // For Mac OS X 10.* minor version is off by 4 from Darwin's major
    // version, e.g. 5.* is v10.1.*, 6.* is v10.2.* and so on.
    // Pretend that anything below Darwin v5 is just Mac OS X Cheetah (v10.0).
    major_version = 10;
    minor_version = (0 < (kernel_major_version - 4)) ? (kernel_major_version - 4) : 0;
  } else {
    // Starting from Darwin v20 major version increment in lock-step:
    // Darwin v20 - Mac OS X v11, Darwin v21 - Mac OS X v12, etc
    major_version = (kernel_major_version - 9);
    minor_version = 0;
  }

  // Caveat: MAC_OS_X_VERSION_* is encoded using decimal encoding.
  // Starting at MAC_OS_X_VERSION_10_10 versions use 2 decimal digits for
  // minor version and patch number.
  const int32_t field_multiplier = (kernel_major_version < 14) ? 10 : 100;
#endif
  const int32_t major_multiplier = field_multiplier * field_multiplier;
  const int32_t minor_multiplier = field_multiplier;

  return major_version * major_multiplier + minor_version * minor_multiplier;
}


/*mach_port_t port,
 exception_type_t exceptionType,
 const mach_exception_data_t exceptionData,
 mach_msg_type_number_t dataCount,
 int* stateFlavor,
 const thread_state_t inState,
 mach_msg_type_number_t inStateCount,
 thread_state_t outState,
 mach_msg_type_number_t* outStateCount*/

int caught_signal = 0;
void* expected_fault_at = 0;

// Our custom signal handler for SIGSEGV
void segv_handler(int signo, siginfo_t *info, void *context) {
    ucontext_t *uc = (ucontext_t *)context;
    if (info->si_addr == expected_fault_at) {
        uc->uc_mcontext->__ss.__pc = uc->uc_mcontext->__ss.__lr;
        uc->uc_mcontext->__ss.__x[0] = 0xDEAD;
        caught_signal = 1;
        return;
    }
    printf("stopped at %p / %p\n", info->si_addr, uc->uc_mcontext->__ss.__pc);
    abort();
}

typedef int (*square_t)(int);

int InvokeWithHandler(square_t f) {
    printf("Starting program.\n");

    printf("Calling my_function...\n");
    expected_fault_at = (void*)f;
    caught_signal = 0;
    int result = f(10);
    printf("my_function returned %x (caught %s).\n", result, caught_signal ? "yes" : "no");

    return EXIT_SUCCESS;
}

extern void RemoveExceptionHandler(void);


void foo(void) {
    int32_t maj,min;
    GetDarwinKernelVersionFromUname(&maj, &min);

    printf("RUNNING on %d.%d - %d\n", maj, min, DarwinVersionInternal());
    
    const size_t kAllocSize = 512 * 1024;

    uint64_t start = mach_absolute_time();
    //void* ptr = ASK_DEBUGGER_TO_ALLOCATE_PAGE(kAllocSize); /* mmap(NULL, kAllocSize, PROT_READ | PROT_EXEC , MAP_ANON | MAP_PRIVATE, -1, 0) */;
    void* ptr = mmap(NULL, kAllocSize, PROT_READ | PROT_EXEC , MAP_ANON | MAP_PRIVATE, -1, 0);
    uint64_t end = mach_absolute_time();
    PrintTime("ASK_DEBUGGER_TO_ALLOCATE_PAGE", end - start);

    char errbuf[256];
    if (ptr == MAP_FAILED) {
        strerror_r(errno, errbuf, 256);
    }
    printf("mmap returned: %p %d (%s)\n", ptr, errno, ptr == MAP_FAILED ? errbuf : "no error");

    vm_address_t buf_rx = (vm_address_t)ptr;
    vm_address_t buf_rw = 0;
    vm_prot_t cur_prot, max_prot;

    kern_return_t ret = vm_remap(mach_task_self(), &buf_rw, kAllocSize, /*mask=*/0,
            VM_FLAGS_ANYWHERE, mach_task_self(), buf_rx, /*copy=*/FALSE, &cur_prot,
            &max_prot, VM_INHERIT_NONE);
    if (ret != KERN_SUCCESS) {
        fprintf(stderr, "Failed to remap RX region %d\n", ret);
        return;
    }

    // Protect region as RX
    // ret = vm_protect(mach_task_self(), buf_rx, kAllocSize, FALSE,
    //    VM_PROT_READ | VM_PROT_EXECUTE);
    // if (ret != KERN_SUCCESS) {
    //    fprintf(stderr, "Failed to set RX protection %d\n", ret);
    //    return;
    // }

    if (mprotect(buf_rw, kAllocSize, PROT_READ | PROT_WRITE) != 0) {
        strerror_r(errno, errbuf, 256);
        printf("mprotect failed: %s\n", errbuf);
        return;
    }


    start = mach_absolute_time();
    // NOTIFY_DEBUGGER_ABOUT_RX_PAGES((void*)buf_rx, kAllocSize);
    end = mach_absolute_time();

    PrintTime("NOTIFY_DEBUGGER_ABOUT_RX_PAGES", end - start);

    // ret = vm_protect(mach_task_self(), buf_rw, kAllocSize, FALSE,
    //        VM_PROT_READ | VM_PROT_WRITE);
    //if (ret != KERN_SUCCESS) {
    //    fprintf(stderr, "Failed to set RW protection %d\n", ret);
    //    return;
    // }

    for (int i = 0; i < 100; i++) {
        if (mprotect(buf_rw, kAllocSize, PROT_READ | PROT_WRITE) != 0) {
            strerror_r(errno, errbuf, 256);
            printf("[%d|1] mprotect failed: %s\n", i, errbuf);
            return;
        }

        const int32_t kCode[2] = {
            0x1b007c00,  // mul w0, w0, w0
            0xd65f03c0    // ret
        };

        void* base = ((char*)buf_rw) + sizeof(int32_t) * 2 * i;

        memcpy(base, kCode, sizeof(int32_t) * 2);
        sys_icache_invalidate(base, sizeof(int32_t) * 2);

        if (mprotect(buf_rw, kAllocSize, PROT_READ | PROT_EXEC) != 0) {
            strerror_r(errno, errbuf, 256);
            printf("[%d|2] mprotect failed: %s\n", i, errbuf);
            return;
        }
    }
    
    InstallExceptionHandler();

    printf("trying call through RW\n");
    InvokeWithHandler((square_t)buf_rw);
    printf("trying call through RX\n");
    InvokeWithHandler((square_t)buf_rx);
    
    RemoveExceptionHandler();

    square_t f = (square_t)(((char*)buf_rw) + sizeof(int32_t) * 2 * 0);
    if (f(11) != 121) {
        printf("incorrect result from f(11): expected 121 got %d\n", f(11));
        return;
    }
    
    printf("before call (via RX)\n");
    for (int i = 0; i < 100; i++) {
        square_t f = (square_t)(((char*)buf_rx) + sizeof(int32_t) * 2 * i);
        if (f(11) != 121) {
            printf("incorrect result from f(11): expected 121 got %d\n", f(11));
            return;
        }
    }

    for (int i = 0; i < 100; i++) {
        if (mprotect(buf_rw, kAllocSize, PROT_READ | PROT_WRITE) != 0) {
            strerror_r(errno, errbuf, 256);
            printf("[%d|1] mprotect failed: %s\n", i, errbuf);
            return;
         }

        const int32_t kCode[2] = {
            0x531e7400,  // lsl w0, w0, 4
            0xd65f03c0    // ret
        };

        void* base = ((char*)buf_rw) + sizeof(int32_t) * 2 * i;

        memcpy(base, kCode, sizeof(int32_t) * 2);
        sys_icache_invalidate(base, sizeof(int32_t) * 2);

         if (mprotect(buf_rw, kAllocSize, PROT_READ) != 0) {
            strerror_r(errno, errbuf, 256);
            printf("[%d|2] mprotect failed: %s\n", i, errbuf);
            return;
         }
    }

    printf("before call\n");
    typedef int (*square_t)(int);
    for (int i = 0; i < 100; i++) {
        square_t f = (square_t)(((char*)buf_rx) + sizeof(int32_t) * 2 * i);
        if (f(11) != 44) {
            printf("incorrect result from f(11): expected 44 got %d\n", f(11));
            return;
        }
    }
    printf("SUCCESS");

}

#endif
