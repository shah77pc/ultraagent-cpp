"""Offline native TUI smoke: python cpp-agent/test_tui_conpty.py [path/to/ultraagent-cpp.exe]."""

import argparse
from contextlib import ExitStack, contextmanager
import ctypes as c
from ctypes import wintypes as w
import os
from pathlib import Path
from queue import Empty, Queue
import subprocess
import sys
import tempfile
from threading import Thread
from time import monotonic


TIMEOUT = 8
PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE = 0x20016
EXTENDED_STARTUPINFO_PRESENT = 0x00080000
WAIT_OBJECT_0 = 0
WAIT_TIMEOUT = 258


class Coord(c.Structure):
    _fields_ = [("x", w.SHORT), ("y", w.SHORT)]


class StartupInfo(c.Structure):
    _fields_ = [
        ("cb", w.DWORD), ("reserved", w.LPWSTR), ("desktop", w.LPWSTR), ("title", w.LPWSTR),
        ("x", w.DWORD), ("y", w.DWORD), ("x_size", w.DWORD), ("y_size", w.DWORD),
        ("x_count", w.DWORD), ("y_count", w.DWORD), ("fill", w.DWORD), ("flags", w.DWORD),
        ("show", w.WORD), ("reserved_size", w.WORD), ("reserved_data", c.c_void_p),
        ("input", w.HANDLE), ("output", w.HANDLE), ("error", w.HANDLE),
    ]


class StartupInfoEx(c.Structure):
    _fields_ = [("info", StartupInfo), ("attrs", c.c_void_p)]


class ProcessInfo(c.Structure):
    _fields_ = [("process", w.HANDLE), ("thread", w.HANDLE), ("pid", w.DWORD), ("tid", w.DWORD)]


def win_api():
    api = c.WinDLL("kernel32", use_last_error=True)

    def bind(name, result, *arguments):
        function = getattr(api, name)
        function.argtypes, function.restype = arguments, result

    ptr, size, dword, handle = c.c_void_p, c.c_size_t, w.DWORD, w.HANDLE
    bind("CreatePseudoConsole", w.LONG, Coord, handle, handle, dword, c.POINTER(handle))
    bind("ResizePseudoConsole", w.LONG, handle, Coord)
    bind("ClosePseudoConsole", None, handle)
    bind("InitializeProcThreadAttributeList", w.BOOL, ptr, dword, dword, c.POINTER(size))
    bind("UpdateProcThreadAttribute", w.BOOL, ptr, dword, size, ptr, size, ptr, ptr)
    bind("DeleteProcThreadAttributeList", None, ptr)
    bind("CreateProcessW", w.BOOL, w.LPCWSTR, w.LPWSTR, ptr, ptr, w.BOOL, dword, ptr, w.LPCWSTR,
         c.POINTER(StartupInfoEx), c.POINTER(ProcessInfo))
    bind("CloseHandle", w.BOOL, handle)
    bind("WaitForSingleObject", dword, handle, dword)
    bind("TerminateProcess", w.BOOL, handle, w.UINT)
    bind("GetExitCodeProcess", w.BOOL, handle, c.POINTER(dword))
    return api


def check(ok):
    if not ok:
        raise c.WinError(c.get_last_error())


def check_hresult(status, operation):
    if status < 0:
        raise OSError(f"{operation} failed: 0x{status & 0xffffffff:08x}")


def start_process(api, console, binary, workspace):
    size = c.c_size_t()
    api.InitializeProcThreadAttributeList(None, 1, 0, c.byref(size))  # Query the required size.
    check(size.value > 0)
    attrs = c.create_string_buffer(size.value)
    check(api.InitializeProcThreadAttributeList(attrs, 1, 0, c.byref(size)))
    try:
        check(api.UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                            console, c.sizeof(console), None, None))
        startup = StartupInfoEx()
        startup.info.cb = c.sizeof(startup)
        startup.attrs = c.cast(attrs, c.c_void_p)
        process = ProcessInfo()
        # Bind to CONIN$/CONOUT$ from inside the pseudoconsole, rather than
        # inheriting the harness' handles (which can be non-console pipes).
        command = c.create_unicode_buffer(subprocess.list2cmdline([
            sys.executable, str(Path(__file__).resolve()), "--conpty-child", str(binary),
        ]))
        check(api.CreateProcessW(sys.executable, command, None, None, False, EXTENDED_STARTUPINFO_PRESENT,
                                 None, workspace, c.byref(startup), c.byref(process)))
        api.CloseHandle(process.thread)
        return process.process
    finally:
        api.DeleteProcThreadAttributeList(attrs)


class Session:
    def __init__(self, api, console, process, keys, output):
        self.api, self.console, self.process = api, console, process
        self.keys, self.output = keys, output
        self.transcript = bytearray()

    def send(self, data):
        if self.keys.write(data) != len(data):
            raise OSError("Incomplete write to the ConPTY input pipe")

    def resize(self, columns, rows):
        check_hresult(self.api.ResizePseudoConsole(self.console, Coord(columns, rows)), "ResizePseudoConsole")

    def expect(self, expected, since=0):
        deadline = monotonic() + TIMEOUT
        while self.transcript.find(expected, since) < 0:
            try:
                left = deadline - monotonic()
                if left <= 0:
                    raise Empty
                chunk = self.output.get(timeout=left)
            except Empty:
                raise RuntimeError(f"Timed out waiting for {expected!r}") from None
            if isinstance(chunk, OSError):
                raise chunk
            if chunk is None:
                raise RuntimeError(f"ConPTY closed while waiting for {expected!r}")
            self.transcript.extend(chunk)

    def wait_for_success(self):
        result = self.api.WaitForSingleObject(self.process, TIMEOUT * 1000)
        if result == WAIT_TIMEOUT:
            raise RuntimeError("The native client did not quit")
        check(result == WAIT_OBJECT_0)
        code = w.DWORD()
        check(self.api.GetExitCodeProcess(self.process, c.byref(code)))
        if code.value:
            raise RuntimeError(f"The native client exited with status {code.value}")


@contextmanager
def pseudoconsole(binary, workspace):
    import msvcrt

    api = win_api()
    with ExitStack() as cleanup:
        child_in, host_in = os.pipe()
        child_in = cleanup.enter_context(os.fdopen(child_in, "rb", buffering=0))
        host_in = cleanup.enter_context(os.fdopen(host_in, "wb", buffering=0))
        host_out, child_out = os.pipe()
        host_out = cleanup.enter_context(os.fdopen(host_out, "rb", buffering=0))
        child_out = cleanup.enter_context(os.fdopen(child_out, "wb", buffering=0))
        console = w.HANDLE()
        check_hresult(api.CreatePseudoConsole(Coord(90, 24), msvcrt.get_osfhandle(child_in.fileno()),
                                              msvcrt.get_osfhandle(child_out.fileno()), 0, c.byref(console)),
                      "CreatePseudoConsole")
        child_in.close()
        child_out.close()
        output = Queue()

        def drain_output():
            try:
                while chunk := host_out.read(4096):
                    output.put(chunk)
            except OSError as error:
                output.put(error)
            finally:
                output.put(None)

        # Keep reading during ClosePseudoConsole, which can flush output on older Windows.
        reader = Thread(target=drain_output, name="ConPTY output", daemon=True)
        reader.start()
        cleanup.callback(reader.join, TIMEOUT)
        cleanup.callback(api.ClosePseudoConsole, console)
        process = start_process(api, console, binary, workspace)
        cleanup.callback(api.CloseHandle, process)

        def ensure_stopped():
            if api.WaitForSingleObject(process, 0) == WAIT_TIMEOUT:
                api.TerminateProcess(process, 1)
                api.WaitForSingleObject(process, TIMEOUT * 1000)

        cleanup.callback(ensure_stopped)
        session = Session(api, console, process, host_in, output)
        try:
            yield session
        except Exception:
            print(f"ConPTY tail: {bytes(session.transcript[-2250:])!r}", file=sys.stderr)
            raise


def run_native_child(binary):
    with open("CONIN$", "rb", buffering=0) as keys, open("CONOUT$", "wb", buffering=0) as display:
        # Deliberately start idle. The only submitted line below is the local /quit command.
        env = os.environ.copy()
        env.update(ULTRAAGENT_SAMPLE_SLUG="fixture-slug", ULTRAAGENT_SAMPLE_TOKEN="fixture-token")
        return subprocess.run([binary, "--workspace", os.getcwd(), "--no-tools",
                               "--sample-url", "http://127.0.0.1:9/api/frame/sample/call?org=fixture"],
                              env=env, stdin=keys, stdout=display, stderr=display, timeout=90).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    default = Path(__file__).parent / "build-tui" / "Release" / "ultraagent-cpp.exe"
    parser.add_argument("binary", type=Path, nargs="?", default=default)
    args = parser.parse_args()
    if os.name != "nt" or not hasattr(c.WinDLL("kernel32"), "CreatePseudoConsole"):
        parser.exit(77, "SKIP: Windows 10 1809 or newer with ConPTY is required.\n")
    binary = args.binary.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="ultraagent-tui-smoke-") as workspace:
        with pseudoconsole(binary, workspace) as terminal:
            terminal.expect(b"ULTRAAGENT")
            terminal.expect(b"Describe a task below to begin")
            terminal.expect(b"READY")
            overview = len(terminal.transcript)
            terminal.send(b"\x1bOR")  # F3, SS3 form
            terminal.expect(b"Enter open", since=overview)
            focused = len(terminal.transcript)
            terminal.send(b"\x1bOR")
            terminal.expect(b"Describe a task below to begin", since=focused)

            terminal.send(b"tst")
            terminal.expect(b"tst", since=focused)
            shrinking = len(terminal.transcript)
            terminal.resize(9, 2)
            terminal.expect(b"Descri", since=shrinking)
            terminal.expect(b"tst", since=terminal.transcript.index(b"Descri", shrinking))
            editing = len(terminal.transcript)
            terminal.send(b"\x1b[D\x1b[De")  # Left, Left, insert 'e' in the draft.
            terminal.expect(b"test", since=editing)
            growing = len(terminal.transcript)
            terminal.resize(90, 24)
            terminal.expect(b"ULTRAAGENT", since=growing)
            terminal.expect(b"test", since=terminal.transcript.index(b"ULTRAAGENT", growing))
            terminal.send(b"\x03")  # Discard the draft without submitting it.
            terminal.wait_for_success()

        # Test /quit in a fresh client so there is no previous draft to submit.
        with pseudoconsole(binary, workspace) as terminal:
            terminal.expect(b"Describe a task below to begin")
            terminal.send(b"/quit\r")
            terminal.wait_for_success()
    print("PASS: native ConPTY launch, F3 overview, compact resize and editing, Ctrl+C, and /quit")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--conpty-child":
        raise SystemExit(run_native_child(sys.argv[2]))
    main()
