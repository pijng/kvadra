/* Streaming microWakeWord v2 model instances (docs/research/wakeword.md, «Как заменить
 * модель»). The .tflite is embedded in flash by CMakeLists.txt EMBED_FILES and read in place, so
 * the weights cost no RAM.
 *
 * Per instance everything the interpreter writes lives in PSRAM: the tensor arena (size from the
 * caller, from the model manifest) and the 1 024 B resource-variable arena (the streaming
 * buffers themselves are allocated from the main arena). The 13-operator resolver is built once
 * and shared: after construction it is read-only, so two instances can invoke from two tasks.
 * Nothing is file-scope mutable except that resolver. */

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

#include "voice_model.h"

namespace {

constexpr const char *TAG = "voice_model";

/* 1 024 B is enough for the resource-variable bookkeeping (8 slots, ESPHome uses the same size);
 * the variable buffers live in the main arena. */
constexpr size_t kVarArenaSize = 1024;
constexpr int kVarCount = 8;

constexpr int kFramesPerInvoke = 3;
constexpr int kChannels = 40;
constexpr size_t kFrameBytes = static_cast<size_t>(kChannels);

/* 13 distinct builtin operators, 55 nodes in total (docs/research/wakeword.md,
 * «Как заменить модель»). */
constexpr int kOpCount = 13;

constexpr uint32_t kAllocCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

/* Built on first use; C++ function-local static initialisation is thread-safe, so two tasks
 * opening a model for the first time cannot interleave the Add* calls. */
class Resolver {
public:
    Resolver() : ready_(add_ops()) {}

    bool ready() const { return ready_; }
    tflite::MicroMutableOpResolver<kOpCount> &get() { return resolver_; }

private:
    bool add_ops()
    {
#define ADD_OP(op)                                                        \
    do {                                                                  \
        if (resolver_.op() != kTfLiteOk) {                                \
            ESP_LOGE(TAG, "op resolver: " #op " failed");                 \
            return false;                                                 \
        }                                                                 \
    } while (0)
        ADD_OP(AddCallOnce);
        ADD_OP(AddVarHandle);
        ADD_OP(AddReadVariable);
        ADD_OP(AddAssignVariable);
        ADD_OP(AddReshape);
        ADD_OP(AddConcatenation);
        ADD_OP(AddStridedSlice);
        ADD_OP(AddConv2D);
        ADD_OP(AddDepthwiseConv2D);
        ADD_OP(AddSplitV);
        ADD_OP(AddFullyConnected);
        ADD_OP(AddLogistic);
        ADD_OP(AddQuantize);
#undef ADD_OP
        return true;
    }

    tflite::MicroMutableOpResolver<kOpCount> resolver_;
    bool ready_;
};

Resolver &resolver()
{
    static Resolver instance;
    return instance;
}

}  // namespace

struct vm {
    alignas(16) uint8_t interp_storage[sizeof(tflite::MicroInterpreter)];
    const tflite::Model *model;
    tflite::MicroInterpreter *interp;
    uint8_t *arena;
    uint8_t *var_arena;
    size_t arena_bytes;
    int slot;
    bool invoke_error_logged;
};

namespace {

/* Build the interpreter over the already allocated arenas. A fresh MicroAllocator re-plans the
 * whole arena, and the model's CALL_ONCE subgraph initialises the streaming variables again from
 * scratch: this is what makes a new session independent of the previous one (a plain reset of
 * the resource tensors is not enough, see docs §3.3). */
TfLiteStatus build_interpreter(vm_t *vm)
{
    tflite::MicroAllocator *var_alloc =
        tflite::MicroAllocator::Create(vm->var_arena, kVarArenaSize);
    if (var_alloc == nullptr) {
        ESP_LOGE(TAG, "variable allocator: out of memory");
        return kTfLiteError;
    }
    tflite::MicroResourceVariables *vars =
        tflite::MicroResourceVariables::Create(var_alloc, kVarCount);
    if (vars == nullptr) {
        ESP_LOGE(TAG, "resource variables: out of memory");
        return kTfLiteError;
    }

    vm->interp = new (vm->interp_storage)
        tflite::MicroInterpreter(vm->model, resolver().get(), vm->arena, vm->arena_bytes, vars);

    TfLiteStatus status = vm->interp->AllocateTensors();
    if (status == kTfLiteOk) {
        TfLiteTensor *input = vm->interp->input(0);
        TfLiteTensor *output = vm->interp->output(0);
        if (input == nullptr || output == nullptr || input->type != kTfLiteInt8 ||
            output->type != kTfLiteUInt8 || input->bytes != kFrameBytes * kFramesPerInvoke) {
            ESP_LOGE(TAG, "unexpected model tensors");
            status = kTfLiteError;
        }
    }

    if (status != kTfLiteOk) {
        vm->interp->~MicroInterpreter();
        vm->interp = nullptr;
    }
    return status;
}

}  // namespace

extern "C" vm_t *vm_open(const uint8_t *model, size_t len, size_t arena_bytes)
{
    if (model == nullptr || len < 16 || arena_bytes == 0) {
        ESP_LOGE(TAG, "model: bad arguments");
        return nullptr;
    }
    if (!resolver().ready()) {
        return nullptr;
    }

    vm_t *vm = static_cast<vm_t *>(heap_caps_aligned_alloc(16, sizeof *vm, kAllocCaps));
    if (vm == nullptr) {
        ESP_LOGE(TAG, "model: no PSRAM for the instance");
        return nullptr;
    }
    std::memset(vm, 0, sizeof *vm);

    vm->model = tflite::GetModel(model);
    if (vm->model == nullptr || vm->model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "unsupported model (schema %u, expected %u)",
                 vm->model == nullptr ? 0u : static_cast<unsigned>(vm->model->version()),
                 static_cast<unsigned>(TFLITE_SCHEMA_VERSION));
        heap_caps_free(vm);
        return nullptr;
    }

    /* PSRAM only: tens of KB of internal RAM would not fit next to Wi-Fi + BLE. */
    vm->arena = static_cast<uint8_t *>(
        heap_caps_aligned_alloc(16, arena_bytes, kAllocCaps));
    vm->var_arena = static_cast<uint8_t *>(
        heap_caps_aligned_alloc(16, kVarArenaSize, kAllocCaps));
    if (vm->arena == nullptr || vm->var_arena == nullptr) {
        ESP_LOGE(TAG, "no PSRAM for the tensor arena");
        heap_caps_free(vm->arena);
        heap_caps_free(vm->var_arena);
        heap_caps_free(vm);
        return nullptr;
    }
    vm->arena_bytes = arena_bytes;

    if (build_interpreter(vm) != kTfLiteOk) {
        ESP_LOGE(TAG, "AllocateTensors failed");
        heap_caps_free(vm->arena);
        heap_caps_free(vm->var_arena);
        heap_caps_free(vm);
        return nullptr;
    }

    vm->slot = 0;
    vm->invoke_error_logged = false;
    ESP_LOGI(TAG, "model %u B, arena used %u of %u B",
             static_cast<unsigned>(len), static_cast<unsigned>(vm->interp->arena_used_bytes()),
             static_cast<unsigned>(arena_bytes));
    return vm;
}

extern "C" void vm_close(vm_t *vm)
{
    if (vm == nullptr) {
        return;
    }
    if (vm->interp != nullptr) {
        vm->interp->~MicroInterpreter();
        vm->interp = nullptr;
    }
    heap_caps_free(vm->arena);
    heap_caps_free(vm->var_arena);
    heap_caps_free(vm);
}

extern "C" void vm_reset(vm_t *vm)
{
    if (vm == nullptr || vm->model == nullptr) {
        return;
    }
    if (vm->interp != nullptr) {
        vm->interp->~MicroInterpreter();
        vm->interp = nullptr;
    }
    vm->slot = 0;
    vm->invoke_error_logged = false;

    if (build_interpreter(vm) != kTfLiteOk) {
        /* The arenas stay allocated so vm_close() frees them exactly once; a later reset may
         * still succeed. push() is a no-op (returns -1) until then. */
        ESP_LOGE(TAG, "reset failed, model stopped");
    }
}

extern "C" int vm_push(vm_t *vm, const int8_t frame[kChannels])
{
    if (vm == nullptr || vm->interp == nullptr || frame == nullptr) {
        return -1;
    }

    TfLiteTensor *input = vm->interp->input(0);
    if (input == nullptr || input->data.int8 == nullptr) {
        return -1;
    }
    std::memcpy(input->data.int8 + static_cast<size_t>(vm->slot) * kFrameBytes, frame,
                kFrameBytes);

    if (++vm->slot < kFramesPerInvoke) {
        return -1;
    }
    vm->slot = 0;

    if (vm->interp->Invoke() != kTfLiteOk) {
        if (!vm->invoke_error_logged) {
            ESP_LOGE(TAG, "Invoke failed");
            vm->invoke_error_logged = true;
        }
        return -1;
    }
    vm->invoke_error_logged = false;

    TfLiteTensor *output = vm->interp->output(0);
    if (output == nullptr || output->data.uint8 == nullptr) {
        return -1;
    }
    return static_cast<int>(output->data.uint8[0]);
}

extern "C" size_t vm_arena_used(const vm_t *vm)
{
    return vm != nullptr && vm->interp != nullptr ? vm->interp->arena_used_bytes() : 0;
}
