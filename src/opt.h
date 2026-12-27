#ifndef GLOWLANG_OPT_H
#define GLOWLANG_OPT_H

#include "glowlang.h"

// Optimize register-based bytecode using pseudo-SSA passes
void optimize_bytecode(Bytecode *bc);

/* The registers an instruction may read, r and all in from..to, and the one it
   always writes before the next instruction, or -1. */
typedef struct { int w, n, r[3], from, to; } OpTouch;
void op_touch(const Instruction *p, OpTouch *t);
/* Can instruction p, run by compiled code, change register r? */
int op_may_write(const Instruction *p, int r);
/* Is register x overwritten before anything can read it, on every path from instruction from? */
int bc_reg_dead_from(const Bytecode *bc, int from, int x);

#endif
