/* C embedding API for the GlowLang runtime.
 *
 * Build the runtime as a static library (`make lib` on Linux/macOS, or the
 * `glowlang_embed` CMake target) and include this header in the host C or C++
 * program. Only one GlowLang runtime may be active per process; call
 * glow_embed_init() on the host thread before any other call.
 */
#ifndef GLOWLANG_EMBED_H
#define GLOWLANG_EMBED_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t GlowValue;
typedef GlowValue (*GlowHostFn)(int argc, const GlowValue *argv);

void glow_embed_init(void);
void glow_embed_cleanup(void);

/* Evaluate a GlowLang string or file in the top-level environment.
   Returns 0 on success (writing the trailing expression's value, or none, to
   *out when out != NULL), or non-zero on syntax or runtime error. */
int glow_embed_eval(const char *source, const char *filename, GlowValue *out);
int glow_embed_eval_file(const char *path, GlowValue *out);

void glow_embed_set_global(const char *name, GlowValue val);
GlowValue glow_embed_get_global(const char *name);
void glow_embed_register_fn(const char *name, GlowHostFn fn);

/* Call a callable GlowValue (function, lambda, class, bound method).
   Returns 0 on success (result in *out when out != NULL), non-zero on error. */
int glow_embed_call(GlowValue callable, int argc, const GlowValue *argv, GlowValue *out);

/* A C body for a typed GlowLang function. Each argument arrives unboxed by
   its declared type (.i for int, .f for float, .b for bool) and the result
   goes back the same way. Return 0 with *ret set, or non-zero to run the
   function's GlowLang body instead: for an overflow, a division by zero, or
   anything else the C code does not handle. A call that returns non-zero
   must have had no effect, since the GlowLang body then does the work. */
/* A borrowed view, valid only during this call. */
double glow_half_to_double(uint16_t h);
typedef struct { const void *data; int64_t count; int dtype; const void *owner; } GlowCBuffer;
typedef union { int64_t i; double f; int b; const GlowCBuffer *buffer; } GlowCValue;
typedef int (*GlowCBody)(const GlowCValue *args, GlowCValue *ret);
/* Give the top-level function name a C body, before the code that defines
   the function is evaluated (it may be called before glow_embed_init). It
   applies to the program's own functions, not to those of a module the
   program loads with `use`. Every parameter (at most 15) and the return
   value must be declared int, float or bool. Parameters may also be typed
   buffers (.buffer, check dtype before reading). Other functions keep only
   its GlowLang body. Calls run the C body whenever each argument has its
   declared type (an int passes for a float). */
void glow_embed_set_c_body(const char *name, GlowCBody fn);

/* Raise a runtime error from inside a GlowHostFn and return none. */
GlowValue glow_embed_raise(const char *message);
/* Message of the most recent eval/call failure, or NULL if the last call succeeded. */
const char *glow_embed_last_error(void);

GlowValue glow_val_none(void);
GlowValue glow_val_bool(int b);
GlowValue glow_val_int(int64_t n);
GlowValue glow_val_double(double d);
GlowValue glow_val_string(const char *s);
GlowValue glow_val_string_len(const char *s, size_t len);

int glow_is_none(GlowValue v);
int glow_is_bool(GlowValue v);
int glow_is_int(GlowValue v);
int glow_is_double(GlowValue v);
int glow_is_string(GlowValue v);

int glow_to_bool(GlowValue v);
int64_t glow_to_int(GlowValue v);
double glow_to_double(GlowValue v);
/* UTF-8 bytes of a string value (flattens ropes if needed), or NULL if v is
   not a string. The returned pointer stays valid until the next GC cycle. */
const char *glow_to_cstring(GlowValue v, size_t *len_out);

#ifdef __cplusplus
}
#endif

#endif
