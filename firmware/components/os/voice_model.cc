/* Wake word inference: the streaming kvadra-v1 model (kvadra.tflite, embedded in flash) on
 * TensorFlow Lite Micro. One feature frame per 10 ms; the model input holds three frames
 * [1, 3, 40], so every third push invokes and yields the uint8 probability 0..255.
 *
 * Everything the interpreter writes lives in PSRAM: the 30 000 B tensor arena and the 1 024 B
 * resource-variable arena (the six streaming buffers themselves are allocated from the main
 * arena). The weights stay in flash: the model is accessed through the embedded read-only
 * array, so it costs no RAM. See docs/research/wakeword-runtime.md, sections 1 and 3. */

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

extern "C" {
#include "os_internal.h"

/* kvadra.tflite from components/os/CMakeLists.txt EMBED_FILES (target_add_binary_data). */
extern const uint8_t kvadra_tflite_start[] asm("_binary_kvadra_tflite_start");
extern const uint8_t kvadra_tflite_end[] asm("_binary_kvadra_tflite_end");
}

namespace {

constexpr const char *TAG = "voice_model";

/* From the model manifest (wakeword/models/kvadra-v1/kvadra.json): 30 000 B, conservative. The
 * actual use is logged once at init; the arena is not shrunk until it has been measured on the
 * board. 1 024 B is enough for the resource-variable bookkeeping (8 slots, ESPHome uses the same
 * size); the variable buffers live in the main arena. */
constexpr size_t kArenaSize = 30000;
constexpr size_t kVarArenaSize = 1024;
constexpr int kVarCount = 8;

constexpr int kFramesPerInvoke = 3;
constexpr int kChannels = 40;
constexpr size_t kFrameBytes = static_cast<size_t>(kChannels);

/* 13 distinct builtin operators, 55 nodes in total (docs/research/wakeword-runtime.md 1.3). */
constexpr int kOpCount = 13;

alignas(16) uint8_t s_interp_storage[sizeof(tflite::MicroInterpreter)];

tflite::MicroMutableOpResolver<kOpCount> s_resolver;
bool s_resolver_ready;

const tflite::Model *s_model;
tflite::MicroInterpreter *s_interp;
uint8_t *s_arena;
uint8_t *s_var_arena;
int s_slot;
bool s_ready;
bool s_invoke_error_logged;

bool add_ops(void)
{
    if (s_resolver_ready) {
        return true;
    }
#define ADD_OP(op)                                                        \
    do {                                                                  \
        if (s_resolver.op() != kTfLiteOk) {                               \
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
    s_resolver_ready = true;
    return true;
}

/* Build the interpreter over the already allocated arenas. A fresh MicroAllocator re-plans the
 * whole arena, and the new interpreter's CALL_ONCE op has not run yet, so the six streaming
 * variables are initialised again from scratch: this is what makes a new session independent of
 * the previous one (a plain reset of the resource tensors is not enough, see 3.3). */
TfLiteStatus build_interpreter(void)
{
    tflite::MicroAllocator *var_alloc =
        tflite::MicroAllocator::Create(s_var_arena, kVarArenaSize);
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

    s_interp = new (s_interp_storage)
        tflite::MicroInterpreter(s_model, s_resolver, s_arena, kArenaSize, vars);

    TfLiteStatus status = s_interp->AllocateTensors();
    if (status == kTfLiteOk) {
        TfLiteTensor *input = s_interp->input(0);
        TfLiteTensor *output = s_interp->output(0);
        if (input == nullptr || output == nullptr || input->type != kTfLiteInt8 ||
            output->type != kTfLiteUInt8 || input->bytes != kFrameBytes * kFramesPerInvoke) {
            ESP_LOGE(TAG, "unexpected model tensors");
            status = kTfLiteError;
        }
    }

    if (status != kTfLiteOk) {
        s_interp->~MicroInterpreter();
        s_interp = nullptr;
    }
    return status;
}
}  // namespace

extern "C" esp_err_t voice_model_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    if (!add_ops()) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    s_model = tflite::GetModel(kvadra_tflite_start);
    if (s_model == nullptr || s_model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "unsupported model (schema %u, expected %u)",
                 s_model == nullptr ? 0u : static_cast<unsigned>(s_model->version()),
                 static_cast<unsigned>(TFLITE_SCHEMA_VERSION));
        return ESP_ERR_INVALID_VERSION;
    }

    /* PSRAM only: 30 KB of internal RAM would not fit next to Wi-Fi + BLE. */
    s_arena = static_cast<uint8_t *>(
        heap_caps_aligned_alloc(16, kArenaSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_var_arena = static_cast<uint8_t *>(
        heap_caps_aligned_alloc(16, kVarArenaSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_arena == nullptr || s_var_arena == nullptr) {
        ESP_LOGE(TAG, "no PSRAM for the tensor arena");
        heap_caps_free(s_arena);
        heap_caps_free(s_var_arena);
        s_arena = nullptr;
        s_var_arena = nullptr;
        return ESP_ERR_NO_MEM;
    }

    if (build_interpreter() != kTfLiteOk) {
        ESP_LOGE(TAG, "AllocateTensors failed");
        heap_caps_free(s_arena);
        heap_caps_free(s_var_arena);
        s_arena = nullptr;
        s_var_arena = nullptr;
        return ESP_FAIL;
    }

    s_slot = 0;
    s_invoke_error_logged = false;
    s_ready = true;
    ESP_LOGI(TAG, "model %u B, arena used %u of %u B",
             static_cast<unsigned>(kvadra_tflite_end - kvadra_tflite_start),
             static_cast<unsigned>(s_interp->arena_used_bytes()),
             static_cast<unsigned>(kArenaSize));
    return ESP_OK;
}

extern "C" void voice_model_free(void)
{
    if (s_interp != nullptr) {
        s_interp->~MicroInterpreter();
        s_interp = nullptr;
    }
    heap_caps_free(s_arena);
    heap_caps_free(s_var_arena);
    s_arena = nullptr;
    s_var_arena = nullptr;
    s_slot = 0;
    s_ready = false;
    s_invoke_error_logged = false;
}

extern "C" void voice_model_reset(void)
{
    if (!s_ready) {
        return;
    }
    s_interp->~MicroInterpreter();
    s_interp = nullptr;
    s_slot = 0;
    s_invoke_error_logged = false;

    if (build_interpreter() != kTfLiteOk) {
        ESP_LOGE(TAG, "reset failed, model stopped");
        heap_caps_free(s_arena);
        heap_caps_free(s_var_arena);
        s_arena = nullptr;
        s_var_arena = nullptr;
        s_ready = false;
    }
}

extern "C" int voice_model_push(const int8_t frame[kChannels])
{
    if (!s_ready || frame == nullptr) {
        return -1;
    }

    TfLiteTensor *input = s_interp->input(0);
    if (input == nullptr || input->data.int8 == nullptr) {
        return -1;
    }
    std::memcpy(input->data.int8 + static_cast<size_t>(s_slot) * kFrameBytes, frame, kFrameBytes);

    if (++s_slot < kFramesPerInvoke) {
        return -1;
    }
    s_slot = 0;

    if (s_interp->Invoke() != kTfLiteOk) {
        if (!s_invoke_error_logged) {
            ESP_LOGE(TAG, "Invoke failed");
            s_invoke_error_logged = true;
        }
        return -1;
    }
    s_invoke_error_logged = false;

    TfLiteTensor *output = s_interp->output(0);
    if (output == nullptr || output->data.uint8 == nullptr) {
        return -1;
    }
    return static_cast<int>(output->data.uint8[0]);
}

extern "C" size_t voice_model_arena_used(void)
{
    return s_interp != nullptr ? s_interp->arena_used_bytes() : 0;
}
