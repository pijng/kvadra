/* Streaming microWakeWord v2 model instances on TensorFlow Lite Micro.
 *
 * One instance owns its interpreter, its tensor arena and its resource-variable arena (both in
 * PSRAM) and its own streaming state; the weights stay in flash (the embedded .tflite array is
 * read-only) and the 13-operator resolver is shared. push() takes one 40-channel int8 feature
 * frame; the model input holds three frames [1, 3, 40], so every third push invokes and returns
 * the uint8 probability 0..255 (else -1). reset() rebuilds the interpreter, which re-runs the
 * model's initialisation subgraph: that is what makes a session independent of the previous one.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vm vm_t;

/* model/len: the embedded .tflite (flash); arena_bytes: tensor arena size from the model
 * manifest (wake_model.h, rounded up). NULL when the model is unsupported, the tensors do not
 * match the microWakeWord v2 contract or there is no PSRAM. */
vm_t *vm_open(const uint8_t *model, size_t len, size_t arena_bytes);

/* One feature frame; every third frame returns the uint8 probability, otherwise -1 (also -1
 * while the instance has no working interpreter). */
int vm_push(vm_t *vm, const int8_t frame[40]);

/* Drop the streaming state (new session, after a detection). */
void vm_reset(vm_t *vm);

/* Bytes of the tensor arena in use, 0 when not allocated. */
size_t vm_arena_used(const vm_t *vm);

/* Free the interpreter, both arenas and the instance; NULL is a no-op. */
void vm_close(vm_t *vm);

#ifdef __cplusplus
}
#endif
