/* gs_hle.h -- the gs_task (spu_0003) command interpreter, native: the HLE of the task's behaviour
 * (tools/gs_task: gsoracle.py's command types), validated byte for byte against the oracle by hle_test.c.
 * Guest memory is big-endian at mem + ea. Float math goes through the engine's SPU helpers and runs
 * with the SPU's MXCSR (round toward zero, flush-to-zero, DAZ), so the bits are the lifted code's. */
#pragma once
#include <stdint.h>

struct spu_context;
typedef struct gs_hle {
    uint8_t* mem;                 /* guest memory base (vm_base) */
    uint32_t vp_inputs;           /* the vertex program's input mask (the last type 16's word 4) */
    /* the hybrid part: a private SPU context whose local store starts as the task's image and keeps the
     * task's own state caches at their own addresses; the translated math leaves (leaf_*.c) run on it */
    struct spu_context* sctx;
    uint8_t* ls;
    /* where the commands' output goes: guest memory at ea (the harness: a copy; the engine: the SPU's PUT
     * protocol -- coherence, the RSX hook). NULL = a plain copy into mem. */
    void (*put)(struct gs_hle* h, uint32_t ea, const void* src, uint32_t n);
    void* put_user;
    /* the type 5 ring: NULL = this HLE's own (the harness); else the task's allocator in its local store */
    uint32_t (*ring_alloc)(struct gs_hle* h, uint32_t size, uint32_t* io_arg);
} gs_hle;

/* ls_image: the task's local store at load time (its ELF's loadable segments), 256 KB */
int gs_hle_init(gs_hle* h, uint8_t* mem, const uint8_t* ls_image);
int gs_hle_workers(const gs_hle* h);   /* workers still running in the private task (0 = all done) */

/* one 32-byte command (as in the ring, big-endian); 1 = handled, 0 = type not implemented */
int gs_hle_cmd(gs_hle* h, const uint8_t* cmd);
