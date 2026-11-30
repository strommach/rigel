#!/usr/bin/env python3
"""
Minimal zero-dependency Python ctypes FFI example for librigel.

Build the shared library first:
    make shared
Then run:
    python3 examples/embed_python.py
"""

import ctypes
import os
import sys


class RigelSpan(ctypes.Structure):
    _fields_ = [
        ("start", ctypes.c_size_t),
        ("end", ctypes.c_size_t),
    ]


def load_rigel():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ext = "dylib" if sys.platform == "darwin" else ("dll" if os.name == "nt" else "so")
    lib_path = os.path.join(root, f"librigel.{ext}")
    lib = ctypes.CDLL(lib_path)

    lib.rigel_version.restype = ctypes.c_char_p
    lib.rigel_compile.argtypes = [
        ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.POINTER(ctypes.c_int)
    ]
    lib.rigel_compile.restype = ctypes.c_void_p
    lib.rigel_matcher_free.argtypes = [ctypes.c_void_p]
    lib.rigel_find_all.argtypes = [
        ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t,
        ctypes.POINTER(RigelSpan), ctypes.c_size_t,
    ]
    lib.rigel_find_all.restype = ctypes.c_size_t
    return lib


def main():
    lib = load_rigel()
    print(f"Loaded librigel {lib.rigel_version().decode()}")

    pattern = rb"status=[0-9]{3}"
    err = ctypes.c_int(0)
    matcher = lib.rigel_compile(pattern, len(pattern), 0, ctypes.byref(err))
    assert matcher, f"compile failed with code {err.value}"

    try:
        text = b"req1 status=200 ok; req2 status=404 miss; req3 status=503 retry"
        spans = (RigelSpan * 16)()
        count = lib.rigel_find_all(matcher, text, len(text), spans, 16)
        print(f"Found {count} matches:")
        for i in range(count):
            s, e = spans[i].start, spans[i].end
            print(f"  [{s}:{e}] -> {text[s:e].decode()}")
    finally:
        lib.rigel_matcher_free(matcher)


if __name__ == "__main__":
    main()
