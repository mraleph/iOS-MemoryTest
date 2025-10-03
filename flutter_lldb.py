from re import X
import lldb
import datetime

current_debugger = None
ci = None

def alloc_new_rx_page(frame: lldb.SBFrame, bp_loc, extra_args, internal_dict):
    """Intercept ASK_DEBUGGER_TO_ALLOCATE_PAGE and touch the pages."""
    x0 = frame.register["x0"]
    size_in_bytes = x0.GetValueAsAddress()

    error = lldb.SBError()
    result = frame.GetThread().GetProcess().AllocateMemory(
      size_in_bytes,
      lldb.ePermissionsReadable | lldb.ePermissionsExecutable, error)
    if result == lldb.LLDB_INVALID_ADDRESS or not error.Success():
      print(f'Failed to allocate {size_in_bytes} bytes RX page', error)
      return

    x0.SetValueFromCString(f'0x{result:0x}', error)
    if not error.Success():
      print('Failed to update X0 value', error)
      return

def ms(s, e):
  return f'{(e - s) / datetime.timedelta(milliseconds=1)} ms'

def handle_new_rx_page(frame: lldb.SBFrame, bp_loc, extra_args, internal_dict):
    """Intercept NOTIFY_DEBUGGER_ABOUT_RX_PAGES and touch the pages."""
    dt_0 = datetime.datetime.now()
    base = frame.register["x0"].GetValueAsAddress()
    page_len = frame.register["x1"].GetValueAsUnsigned()
    dt_1 = datetime.datetime.now()

    # Note: NOTIFY_DEBUGGER_ABOUT_RX_PAGES will check contents of the
    # first page to see if handled it correctly. This makes diagnosing
    # misconfiguration (e.g. missing breakpoint) easier.
    # data = bytearray(page_len)
    # data[0:8] = b'IHELPED!';

    offset = 0
    while offset <= page_len - 4:
      dt_2 = datetime.datetime.now()
      error = lldb.SBError()
      res = lldb.SBCommandReturnObject()
      if offset == page_len - 4:
        offset = offset - 4
        ci.HandleCommand(f'process plugin packet send \'M{base+offset:x},8:00c0740301000000\'', res)
        # ci.HandleCommand(f'process plugin packet send \'X{base:x},{512*1024}:0\'', res)
        # print(res)
      else:
        ci.HandleCommand(f'process plugin packet send \'M{base+offset:x},8:00c0740301000000\'', res)
      #frame.GetThread().GetProcess().WriteMemory(base + offset, b'IHELPED', error)
      dt_3 = datetime.datetime.now()
      print(f'M command took {ms(dt_2, dt_3)}')
      if not error.Success():
          print(f'Failed to write into {base}[+{offset}]', error)
          return
      offset = offset + 0x4000
    dt_4 = datetime.datetime.now()
    print(f'handle_new_rx_page took total: {ms(dt_0, dt_4)} ({ms(dt_0, dt_1)})')


def handle_new_rx_page1(frame: lldb.SBFrame, bp_loc, extra_args, internal_dict):
    """Intercept NOTIFY_DEBUGGER_ABOUT_RX_PAGES and touch the pages."""
    base = frame.register["x0"].GetValueAsAddress()
    page_len = frame.register["x1"].GetValueAsUnsigned()

    # Note: NOTIFY_DEBUGGER_ABOUT_RX_PAGES will check contents of the
    # first page to see if handled it correctly. This makes diagnosing
    # misconfiguration (e.g. missing breakpoint) easier.
    data = bytearray(page_len)
    data[0:8] = b'IHELPED!';

    error = lldb.SBError()
    frame.GetThread().GetProcess().WriteMemory(base, data, error)
    if not error.Success():
        print(f'Failed to write into {base}[+{offset}]', error)
        return


def __lldb_init_module(debugger: lldb.SBDebugger, _):
    global ci
    ci = debugger.GetCommandInterpreter()
    target = debugger.GetDummyTarget()
    # Caveat: must use BreakpointCreateByRegEx here and not
    # BreakpointCreateByName. For some reasons callback function does not
    # get carried over from dummy target for the later.
    bp = target.BreakpointCreateByRegex("^NOTIFY_DEBUGGER_ABOUT_RX_PAGES$")
    bp.SetScriptCallbackFunction('{}.handle_new_rx_page'.format(__name__))
    bp.SetAutoContinue(True)

    bp = target.BreakpointCreateByRegex("^ASK_DEBUGGER_TO_ALLOCATE_PAGE$")
    bp.SetScriptCallbackFunction('{}.alloc_new_rx_page'.format(__name__))
    bp.SetAutoContinue(True)

    print("-- LLDB integration loaded --")
