#ifndef GLOWLANG_JIT_H
#define GLOWLANG_JIT_H

#include "glowlang.h"

/* Reads the CPU features and GLOW_JIT_DUMP once, at startup. */
void glow_jit_init(void);
void jit_compile(Bytecode *bc);
void jit_compile_specialized(FuncEntry *fe, TypeSignature sig);
void jit_compile_ext(Bytecode *bc, FuncEntry *fe, TypeSignature sig);

// Baseline JIT (Tier 1)
void jit_compile_baseline(Bytecode *bc);
void jit_compile_baseline_ext(Bytecode *bc, FuncEntry *fe, TypeSignature sig);

// On-stack replacement: native entry points at loop headers, compiled after this many rounds
#define GLOW_OSR_THRESHOLD 1000
void jit_compile_osr(Bytecode *bc);

// Tier management
void jit_maybe_tier_up(Bytecode *bc);
void func_maybe_tier_up(FuncEntry *fe);

#endif
