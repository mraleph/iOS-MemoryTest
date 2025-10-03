// Copyright (c) 2012, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#ifndef RUNTIME_PLATFORM_UTILS_MACOS_H_
#define RUNTIME_PLATFORM_UTILS_MACOS_H_

#define DART_HOST_OS_MACOS
#define DART_HOST_OS_IOS

#include <AvailabilityMacros.h>
#include <libkern/OSByteOrder.h>  // NOLINT

#define FATAL(...) ReportFatalError(__FILE__, __LINE__, __VA_ARGS__)

#define RELEASE_ASSERT(cond) do { if (!(cond)) FATAL("%s not true", #cond); } while (0)

constexpr intptr_t KB = 1024;
using uword = uintptr_t;

namespace dart {

void ReportFatalError(const char* file, int line, const char* format, ...) __attribute__((__format__ (__printf__, 3, 0)));
void PrintErr(const char* format, ...) __attribute__((__format__ (__printf__, 1, 0)));

namespace internal {

// Returns the running system's Mac OS X version which matches the encoding
// of MAC_OS_X_VERSION_* defines in AvailabilityVersions.h
int32_t DarwinVersion();

}  // namespace internal

// iOS simulators run on underlying Mac OS X kernel, so questions about
// iOS version are meaningless (and return incorrect results because we
// rely on `uname`).
#if defined(DART_HOST_OS_IOS) && !defined(DART_HOST_OS_SIMULATOR)

// Run-time OS version checks.
#define DEFINE_IS_OS_FUNCS(VERSION_NAME, VALUE)                                \
  inline bool IsAtLeastIOS##VERSION_NAME() {                                   \
    return (internal::DarwinVersion() >= VALUE);                              \
  }

DEFINE_IS_OS_FUNCS(18_4, 180400)
DEFINE_IS_OS_FUNCS(26_0, 260000)

#else

// Run-time OS version checks.
#define DEFINE_IS_OS_FUNCS(VERSION)                                            \
  inline bool IsAtLeastMacOSX##VERSION() {                                     \
    return (MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_X_VERSION_##VERSION) ||    \
           (internal::DarwinVersion() >= MAC_OS_X_VERSION_##VERSION);          \
  }

DEFINE_IS_OS_FUNCS(10_14)

// Returns |nullptr| if the current Mac OS X version satisfies minimum required
// Mac OS X version set during compilation (MAC_OS_X_VERSION_MIN_REQUIRED).
//
// Otherwise returns a malloc allocated error string with human readable
// current and expected versions.
char* CheckIsAtLeastMinRequiredMacOSXVersion();

#endif  // defined(DART_HOST_OS_IOS) && !defined(DART_HOST_OS_SIMULATOR)

}  // namespace dart

#endif  // RUNTIME_PLATFORM_UTILS_MACOS_H_
