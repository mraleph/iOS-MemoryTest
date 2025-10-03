
#include <dispatch/dispatch.h>
#include <dispatch/source.h>
#include <mach/boolean.h>
#include <mach/kern_return.h>
#include <mach/mach.h>
#include <mach/mach_init.h>
#include <mach/mach_port.h>
#include <mach/mach_traps.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <mach/ndr.h>
#include <mach/notify.h>
#include <mach/port.h>
#include <mach/thread_act.h>

#include <cstdio>
#include <cstring>

#define msgh_request_port msgh_local_port
#define MACH_MSGH_BITS_REQUEST(bits) MACH_MSGH_BITS_LOCAL(bits)
#define msgh_reply_port msgh_remote_port
#define MACH_MSGH_BITS_REPLY(bits) MACH_MSGH_BITS_REMOTE(bits)

#define MIG_RETURN_ERROR(X, code)                                \
  {                                                              \
    fprintf(stderr, "MIG ERROR: %s : %d\n", __FILE__, __LINE__); \
    ((mig_reply_error_t *)X)->RetCode = code;                    \
    ((mig_reply_error_t *)X)->NDR = NDR_record;                  \
    return FALSE;                                                \
  }

namespace {

typedef kern_return_t (*MachExceptionRaiseStateHandler)(
    mach_port_t exception_port, exception_type_t exception,
    const mach_exception_data_t code, mach_msg_type_number_t codeCnt,
    int *flavor, const thread_state_t old_state,
    mach_msg_type_number_t old_stateCnt, thread_state_t new_state,
    mach_msg_type_number_t *new_stateCnt);

#pragma pack(push, 4)
constexpr natural_t kMaxCodeCnt = 2;
constexpr natural_t kMaxStateCnt = 1296;

struct RequestChunk0 {
  mach_msg_header_t Head;
  NDR_record_t NDR;
  exception_type_t exception;
  mach_msg_type_number_t codeCnt;  // <= kMaxCodeCnt
  int64_t code[kMaxCodeCnt];       // variadic (codeCnt)
};
constexpr natural_t kMinRequestChunk0Size =
    sizeof(RequestChunk0) - sizeof(RequestChunk0::code);

struct RequestChunk1 {
  int flavor;
  mach_msg_type_number_t old_stateCnt;  // <= kMaxStateCnt
  natural_t old_state[kMaxStateCnt];    // variadic (old_stateCnt)
};
constexpr natural_t kMinRequestChunk1Size =
    sizeof(RequestChunk1) - sizeof(RequestChunk1::old_state);

constexpr natural_t kMinRequestSize =
    kMinRequestChunk0Size + kMinRequestChunk1Size;
constexpr natural_t kMaxRequestSize =
    sizeof(RequestChunk0) + sizeof(RequestChunk1);

struct Reply {
  mach_msg_header_t Head;
  NDR_record_t NDR;
  kern_return_t RetCode;
  int flavor;
  mach_msg_type_number_t new_stateCnt;
  natural_t new_state[kMaxStateCnt];  // variadic
};

constexpr natural_t kMinReplySize = sizeof(Reply) - sizeof(Reply::new_state);
#pragma pack(pop)

kern_return_t HandleMachExceptionRaiseStateMessage(
    mach_port_t exception_port, exception_type_t exception,
    const mach_exception_data_t code, mach_msg_type_number_t codeCnt,
    int *flavor, const thread_state_t old_state,
    mach_msg_type_number_t old_stateCnt, thread_state_t new_state,
    mach_msg_type_number_t *new_stateCnt) {
  arm_unified_thread_state_t *n = (arm_unified_thread_state_t *)new_state;
  arm_unified_thread_state_t *o = (arm_unified_thread_state_t *)old_state;
  *n = *o;
  *new_stateCnt = old_stateCnt;
  fprintf(stderr, "catch_mach_exception_raise_state %d (%p %p)\n", exception,
          o->ts_64.__pc, o->ts_64.__lr);
  n->ts_64.__pc = n->ts_64.__lr;
  return KERN_SUCCESS;
}

boolean_t ProcessMachExceptionRaiseStateMessage(
    mach_msg_header_t *request_header, mach_msg_header_t *reply_header) {
  mig_routine_t routine;

  reply_header->msgh_bits =
      MACH_MSGH_BITS(MACH_MSGH_BITS_REPLY(request_header->msgh_bits), 0);
  reply_header->msgh_remote_port = request_header->msgh_reply_port;
  // Minimal size
  reply_header->msgh_size = (mach_msg_size_t)sizeof(mig_reply_error_t);
  reply_header->msgh_local_port = MACH_PORT_NULL;
  reply_header->msgh_id = request_header->msgh_id + 100;
  reply_header->msgh_reserved = 0;

  if (request_header->msgh_id != 2406) {
    MIG_RETURN_ERROR(reply_header, MIG_BAD_ID);
  }

  if (request_header->msgh_bits & MACH_MSGH_BITS_COMPLEX) {
    MIG_RETURN_ERROR(reply_header, MIG_BAD_ARGUMENTS);
  }

  if (request_header->msgh_size < kMinRequestSize ||
      request_header->msgh_size > kMaxRequestSize) {
    MIG_RETURN_ERROR(reply_header, MIG_BAD_ARGUMENTS);
  }

  auto req0 = reinterpret_cast<RequestChunk0 *>(request_header);
  if (req0->codeCnt > kMaxCodeCnt) {
    MIG_RETURN_ERROR(reply_header, MIG_BAD_ARGUMENTS);
  }

  const auto req0_size =
      kMinRequestChunk0Size + sizeof(*req0->code) * req0->codeCnt;
  if (request_header->msgh_size < (req0_size + kMinRequestChunk1Size)) {
    MIG_RETURN_ERROR(reply_header, MIG_BAD_ARGUMENTS);
  }

  auto req1 = reinterpret_cast<RequestChunk1 *>(
      reinterpret_cast<uint8_t *>(req0) + req0_size);
  if (req1->old_stateCnt > kMaxStateCnt) {
    MIG_RETURN_ERROR(reply_header, MIG_BAD_ARGUMENTS);
  }

  const auto req1_size =
      kMinRequestChunk1Size + sizeof(*req1->old_state) * req1->old_stateCnt;
  const auto req_size = req0_size + req1_size;
  if (request_header->msgh_size != req_size) {
    MIG_RETURN_ERROR(reply_header, MIG_BAD_ARGUMENTS);
  }

  auto reply = reinterpret_cast<Reply *>(reply_header);
  reply->new_stateCnt = kMaxStateCnt;
  reply->RetCode = HandleMachExceptionRaiseStateMessage(
      request_header->msgh_request_port, req0->exception, req0->code,
      req0->codeCnt, &req1->flavor, req1->old_state, req1->old_stateCnt,
      reply->new_state, &reply->new_stateCnt);
  if (reply->RetCode != KERN_SUCCESS) {
    MIG_RETURN_ERROR(reply, reply->RetCode);
  }

  reply->NDR = NDR_record;
  reply->flavor = req1->flavor;
  reply->Head.msgh_size =
      kMinReplySize + sizeof(*reply->new_state) * reply->new_stateCnt;
  return TRUE;
}

dispatch_source_t source = nullptr;
natural_t old_mask_cnt = 0;
exception_mask_t old_exception_mask;
mach_port_t old_handler;
exception_behavior_t old_behavior;
thread_state_flavor_t old_flavor;

}  // namespace

extern "C" void InstallExceptionHandler() {
  mach_port_options_t options;
  memset(&options, 0, sizeof(options));
  options.flags = MPO_INSERT_SEND_RIGHT;

  mach_port_t exceptionPort = MACH_PORT_NULL;
  kern_return_t kr =
      mach_port_construct(mach_task_self(), &options, 0, &exceptionPort);
  if (kr != KERN_SUCCESS) {
    fprintf(stderr, "failed to construct exception port\n");
    return;
  }

  source =
      dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, exceptionPort, 0,
                             DISPATCH_TARGET_QUEUE_DEFAULT);
  if (!source) {
    fprintf(stderr, "failed to construct dispatch source\n");
    return;
  }

  dispatch_source_set_event_handler(source, ^{
    kern_return_t kr = mach_msg_server_once(
        ProcessMachExceptionRaiseStateMessage, kMaxRequestSize, exceptionPort,
        MACH_MSG_TIMEOUT_NONE);
    if (kr != KERN_SUCCESS) {
      fprintf(stderr, "failed to run mach_msg_server_once\n");
      return;
    }
  });
  dispatch_source_set_cancel_handler(source, ^{
    kern_return_t result = mach_port_deallocate(mach_task_self(), exceptionPort);
    if (result != KERN_SUCCESS) {
      fprintf(stderr, "failed to deallocate port\n");
    }
    fprintf(stderr, "dispatch source is canceled\n");
    dispatch_release(source);
    source = nullptr;
  });
  dispatch_resume(source);

  old_mask_cnt = 1;
  kern_return_t result = thread_swap_exception_ports(
      mach_thread_self(), EXC_MASK_BAD_ACCESS, exceptionPort, MACH_EXCEPTION_CODES | EXCEPTION_STATE,
      MACHINE_THREAD_STATE, &old_exception_mask, &old_mask_cnt, &old_handler, &old_behavior, &old_flavor);
  if (result != KERN_SUCCESS) {
    old_mask_cnt = 0;  // TODO: not clear.
    fprintf(stderr, "failed to set exception port\n");
    return;
  }
  fprintf(stderr, "SUCCESS: old mask cnt %d\n", old_mask_cnt);
}

extern "C" void RemoveExceptionHandler() {
    kern_return_t result = thread_set_exception_ports(mach_thread_self(), old_exception_mask, old_handler, old_behavior, old_flavor);
    if (result != KERN_SUCCESS) {
      fprintf(stderr, "failed to restore exception ports\n");
    }

    dispatch_source_cancel(source);
}
