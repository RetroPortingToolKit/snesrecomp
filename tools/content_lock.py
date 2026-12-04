"""Cross-process lock for publishing automatically prepared player content."""
from contextlib import contextmanager
import os
from pathlib import Path


@contextmanager
def exclusive_content_lock(path):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open('a+b') as lock:
        if os.name == 'nt':
            import ctypes
            import ctypes.wintypes as types
            import msvcrt
            kernel = ctypes.WinDLL('kernel32', use_last_error=True)
            class Overlapped(ctypes.Structure):
                _fields_ = [('Internal', ctypes.c_size_t), ('InternalHigh', ctypes.c_size_t),
                            ('Offset', types.DWORD), ('OffsetHigh', types.DWORD), ('Event', types.HANDLE)]
            state = Overlapped()
            kernel.LockFileEx.argtypes = [types.HANDLE, types.DWORD, types.DWORD, types.DWORD, types.DWORD, ctypes.POINTER(Overlapped)]
            kernel.UnlockFileEx.argtypes = [types.HANDLE, types.DWORD, types.DWORD, types.DWORD, ctypes.POINTER(Overlapped)]
            handle = msvcrt.get_osfhandle(lock.fileno())
            if not kernel.LockFileEx(handle, 2, 0, 1, 0, ctypes.byref(state)):
                raise ctypes.WinError(ctypes.get_last_error())
            try:
                yield
            finally:
                kernel.UnlockFileEx(handle, 0, 1, 0, ctypes.byref(state))
        else:
            import fcntl
            fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
            try:
                yield
            finally:
                fcntl.flock(lock.fileno(), fcntl.LOCK_UN)
