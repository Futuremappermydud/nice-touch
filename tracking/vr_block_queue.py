"""OpenVR IVRBlockQueue_005 from Python, through the client API's C function table.

XRService and driver_cv reach the controller queues as OpenVR clients; the driver
context does not offer this interface (it returns an invalid pointer).
"""
import ctypes
from pathlib import Path

LIB = Path("/opt/steamvr/bin/linuxarm64/libopenvr_api.so")
APP_BACKGROUND = 3
ERRORS = {0: "None", 1: "QueueAlreadyExists", 2: "QueueNotFound", 3: "BlockNotAvailable", 4: "InvalidHandle",
          5: "InvalidParam", 6: "ParamMismatch", 7: "InternalError", 8: "AlreadyInitialized",
          9: "OperationIsServerOnly", 10: "TooManyConnections"}
QUEUE_ALREADY_EXISTS = 1
READ_LATEST, READ_NEW, READ_NEXT = 0, 1, 2
OWNER_IS_READER = 1

H = ctypes.c_uint64
PH = ctypes.POINTER(ctypes.c_uint64)
PPV = ctypes.POINTER(ctypes.c_void_p)
C = ctypes.c_int


class FnTable(ctypes.Structure):
    _fields_ = [
        ("Create", ctypes.CFUNCTYPE(C, PH, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32)),
        ("Connect", ctypes.CFUNCTYPE(C, PH, ctypes.c_char_p)),
        ("Destroy", ctypes.CFUNCTYPE(C, H)),
        ("AcquireWriteOnlyBlock", ctypes.CFUNCTYPE(C, H, PH, PPV)),
        ("ReleaseWriteOnlyBlock", ctypes.CFUNCTYPE(C, H, H)),
        ("WaitAndAcquireReadOnlyBlock", ctypes.CFUNCTYPE(C, H, PH, PPV, C, ctypes.c_uint32)),
        ("AcquireReadOnlyBlock", ctypes.CFUNCTYPE(C, H, PH, PPV, C)),
        ("ReleaseReadOnlyBlock", ctypes.CFUNCTYPE(C, H, H)),
        ("QueueHasReader", ctypes.CFUNCTYPE(C, H, ctypes.POINTER(ctypes.c_bool))),
    ]


class BlockQueueError(RuntimeError):
    def __init__(self, what: str, code: int):
        super().__init__(f"{what}: {ERRORS.get(code, code)}")
        self.code = code


class BlockQueues:
    """Owns the OpenVR client connection; call close() to shut it down."""

    def __init__(self):
        self.lib = ctypes.CDLL(str(LIB))
        self.lib.VR_InitInternal.restype = ctypes.c_void_p
        self.lib.VR_InitInternal.argtypes = [ctypes.POINTER(C), C]
        self.lib.VR_GetGenericInterface.restype = ctypes.c_void_p
        self.lib.VR_GetGenericInterface.argtypes = [ctypes.c_char_p, ctypes.POINTER(C)]
        err = C(0)
        self.lib.VR_InitInternal(ctypes.byref(err), APP_BACKGROUND)
        if err.value:
            raise RuntimeError(f"VR_InitInternal failed: {err.value}")
        ptr = self.lib.VR_GetGenericInterface(b"FnTable:IVRBlockQueue_005", ctypes.byref(err))
        if not ptr or err.value:
            self.lib.VR_ShutdownInternal()
            raise RuntimeError(f"no IVRBlockQueue_005: {err.value}")
        self.fn = ctypes.cast(ptr, ctypes.POINTER(FnTable)).contents

    def close(self) -> None:
        self.lib.VR_ShutdownInternal()

    def create(self, path: str, data_size: int, count: int = 4, flags: int = 0, header_size: int = 512) -> tuple[int, bool]:
        """Create the queue, or connect if it exists. Returns (handle, created)."""
        h = H(0)
        r = self.fn.Create(ctypes.byref(h), path.encode(), data_size, header_size, count, flags)
        if r == QUEUE_ALREADY_EXISTS:
            r = self.fn.Connect(ctypes.byref(h), path.encode())
            if r:
                raise BlockQueueError(f"connect {path}", r)
            return h.value, False
        if r:
            raise BlockQueueError(f"create {path}", r)
        return h.value, True

    def connect(self, path: str) -> int:
        h = H(0)
        r = self.fn.Connect(ctypes.byref(h), path.encode())
        if r:
            raise BlockQueueError(f"connect {path}", r)
        return h.value

    def destroy(self, handle: int) -> None:
        self.fn.Destroy(handle)

    def write(self, handle: int, data: bytes) -> bool:
        block, buf = H(0), ctypes.c_void_p()
        if self.fn.AcquireWriteOnlyBlock(handle, ctypes.byref(block), ctypes.byref(buf)) or not buf.value:
            return False
        ctypes.memmove(buf.value, data, len(data))
        self.fn.ReleaseWriteOnlyBlock(handle, block)
        return True

    def read(self, handle: int, size: int, read_type: int = READ_LATEST) -> bytes | None:
        block, buf = H(0), ctypes.c_void_p()
        if self.fn.AcquireReadOnlyBlock(handle, ctypes.byref(block), ctypes.byref(buf), read_type) or not buf.value:
            return None
        data = ctypes.string_at(buf.value, size)
        self.fn.ReleaseReadOnlyBlock(handle, block)
        return data

    def has_reader(self, handle: int) -> bool:
        v = ctypes.c_bool(False)
        self.fn.QueueHasReader(handle, ctypes.byref(v))
        return v.value


if __name__ == "__main__":
    q = BlockQueues()
    try:
        h, created = q.create("/nice_touch/selftest", 48)
        print("handle", hex(h), "created", created)
        print("write", q.write(h, bytes(range(48))))
        print("reader", q.has_reader(h))
        q.destroy(h)
        print("destroyed")
    finally:
        q.close()
