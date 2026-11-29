#!/bin/sh
# The unwinding that docs/proposals/concurrency.md (4.3) depends on, tried on every
# target koo builds for. spike.c has three frames, each with a cleanup, that are compiled
# to LLVM IR. Their personality is renamed to koo_personality, which personality.c
# defines: about forty lines that read LLVM's call-site table and install cleanups only.
# A loop in the innermost frame raises a forced unwind. A stop function runs every
# frame's cleanup and then longjmps to a setjmp boundary. All of this runs on an mmap'd
# 8 MiB stack with a guard page, as a task's does.
#
# Each run must print "drop 3", "drop 2", "drop 1" and "result B drops 3 on an mmap'd
# stack", and exit 0.
#
# The objects (T is one of aarch64-apple-darwin, aarch64-linux-gnu, x86_64-linux-gnu,
# aarch64-linux-musl, x86_64-linux-musl):
#   clang --target=$T -O3 -fexceptions -S -emit-llvm spike.c -o spike.ll
#   sed 's/__gcc_personality_v0/koo_personality/g' spike.ll > k.ll   # must leave none
#   clang --target=$T -O3 -c k.ll -o spike.o
#   clang --target=$T -O2 -c personality.c -o pers.o
#
# Linking:
#   macOS:            clang spike.o pers.o -o spike
#   Linux glibc:      clang [-static] spike.o pers.o -lpthread -o spike
#   Linux musl, as `koo build --target linux-*` links (SC is the Rust toolchain's
#   lib/rustlib/<arch>-unknown-linux-musl/lib/self-contained; RT is koo's
#   linux-<arch>/libkoo_rt.a, which supplies the compiler's builtins):
#     ld.lld -static --eh-frame-hdr --gc-sections -o spike $SC/crt1.o $SC/crti.o \
#       $SC/crtbegin.o spike.o pers.o $SC/libunwind.a $RT $SC/libc.a $SC/crtend.o $SC/crtn.o
#
# The stop function stops at the boundary frame's own CFA (__builtin_dwarf_cfa in the
# noinline boundary), by exact match, and aborts if the unwind ever reaches the end of
# the stack.
#
# Mutation controls, each of which must fail (macOS, -O3):
#   boundary CFA + 1:                         aborts (exit 134)
#   stop function that never stops:           aborts (exit 134)
#   personality that installs no cleanups:    "drops 0", exit 1
# Note: boundary CFA + 16 does NOT fail, because the frame one level up has exactly that
# CFA. The runtime must record the boundary frame's own CFA, never an offset from it.
#
# The runtime does not stop this way after all. In compiler output on arm64,
# __builtin_dwarf_cfa in the guard gave an address 16 bytes from the one the unwinder
# gave the same frame, so no frame matched. koo-rt/src/unwind.c stops at the first frame
# whose instruction pointer is the guard's own return address instead
# (docs/proposals/concurrency.md, 4.3 step 5).
#
# Passed on 2026-11-28 in every configuration, at -O3:
#   macOS arm64;
#   Linux arm64: glibc dynamic, glibc static, and musl static;
#   Linux x86-64 under emulation: glibc dynamic, glibc static, and musl static.
