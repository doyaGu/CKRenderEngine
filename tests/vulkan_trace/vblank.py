"""Record primary display vertical blank wake-ups on 64-bit Windows."""
import argparse
import csv
import ctypes as ct
import math
from pathlib import Path
import time


class Adapter(ct.Structure):
    _fields_ = [("dc", ct.c_void_p), ("handle", ct.c_uint32),
                ("luid", ct.c_uint32 * 2), ("source", ct.c_uint32)]


class WaitEvent(ct.Structure):
    _fields_ = [("handle", ct.c_uint32), ("device", ct.c_uint32), ("source", ct.c_uint32)]


class ScanLine(ct.Structure):
    _fields_ = [("handle", ct.c_uint32), ("source", ct.c_uint32),
                ("blank", ct.c_uint32), ("line", ct.c_uint32)]


def check(status, function, args):
    if status:
        raise OSError(f"{function.__name__} failed with NTSTATUS {status:#010x}")
    return status


def record(stream, seconds):
    if not hasattr(ct, "windll") or ct.sizeof(ct.c_void_p) != 8:
        raise RuntimeError("Run this collector with 64-bit Python on Windows")
    user, gdi = ct.windll.user32, ct.windll.gdi32
    user.GetDC.restype = ct.c_void_p
    user.ReleaseDC.argtypes = [ct.c_void_p, ct.c_void_p]
    for function, argument in [(gdi.D3DKMTOpenAdapterFromHdc, Adapter),
                               (gdi.D3DKMTWaitForVerticalBlankEvent, WaitEvent),
                               (gdi.D3DKMTGetScanLine, ScanLine),
                               (gdi.D3DKMTCloseAdapter, ct.c_uint32)]:
        function.argtypes = [ct.POINTER(argument)]
        function.restype = ct.c_uint32
        function.errcheck = check
    adapter = Adapter(user.GetDC(None))
    if not adapter.dc:
        raise OSError("Cannot open the desktop display context")
    try:
        gdi.D3DKMTOpenAdapterFromHdc(ct.byref(adapter))
    finally:
        user.ReleaseDC(None, adapter.dc)

    try:
        event = WaitEvent(adapter.handle, 0, adapter.source)
        scan = ScanLine(adapter.handle, adapter.source)
        counter = ct.windll.kernel32.QueryPerformanceCounter
        before, after = ct.c_int64(), ct.c_int64()
        writer = csv.writer(stream)
        writer.writerow(("qpc", "blank", "scanline", "wait"))
        end = time.perf_counter() + seconds
        while time.perf_counter() < end:
            counter(ct.byref(before))
            gdi.D3DKMTWaitForVerticalBlankEvent(ct.byref(event))
            counter(ct.byref(after))
            gdi.D3DKMTGetScanLine(ct.byref(scan))
            writer.writerow((after.value, scan.blank, scan.line, after.value - before.value))
    finally:
        gdi.D3DKMTCloseAdapter(ct.byref(ct.c_uint32(adapter.handle)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--seconds", type=float, default=60)
    args = parser.parse_args()
    if not math.isfinite(args.seconds) or args.seconds <= 0:
        parser.error("Expected a positive recording duration")
    with args.output.open("x", newline="", encoding="utf-8") as stream:
        record(stream, args.seconds)
