#include "code_write.h"

#include <kaihen.h>
#include <string.h>

#ifndef KAIHEN_CODE_WRITE_MAX_RANGES
#define KAIHEN_CODE_WRITE_MAX_RANGES  32
#define KAIHEN_CODE_WRITE_MAX_PAYLOAD 4096
#define KaihenRoCommand_WriteCode     65018
#define KaihenRoCommand_AttachProcess 65019
enum { KaihenCodeWriteFlag_CheckExpected = 1 };
typedef struct {
    u64 address;
    u32 size;
    u32 flags;
} KaihenCodeWrite;

static inline Result kaihenAttachProcess(Service* ro) {
    const u64 pid_placeholder = 0;
    return serviceDispatchIn(ro, KaihenRoCommand_AttachProcess, pid_placeholder,
        .in_send_pid = true,
        .in_num_handles = 1,
        .in_handles = { CUR_PROCESS_HANDLE },
    );
}

static inline Result kaihenWriteCode(Service* ro, const KaihenCodeWrite* ranges, size_t count,
                                     const void* payload, size_t payload_size, u64* out_written) {
    const struct {
        u64 pid_placeholder;
        u64 range_count;
    } in = { 0, (u64)count };
    u64 written = 0;
    Result rc = serviceDispatchInOut(ro, KaihenRoCommand_WriteCode, in, written,
        .buffer_attrs = {
            SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
            SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
        },
        .buffers = {
            { ranges, count * sizeof(KaihenCodeWrite) },
            { payload, payload_size },
        },
        .in_send_pid = true,
    );
    if (out_written) *out_written = written;
    return rc;
}
#endif

/* The game SDK's SM client. A process can hold one sm: connection at a
 * time, and the SDK holds it, so the module asks SM through the SDK. */
extern Result nnSmInitialize(void) __asm__("_ZN2nn2sm10InitializeEv") __attribute__((weak, visibility("default")));
extern void nnSmFinalize(void) __asm__("_ZN2nn2sm8FinalizeEv") __attribute__((weak, visibility("default")));
extern Result nnSmGetServiceHandle(Handle* out, const char* name, size_t length)
    __asm__("_ZN2nn2sm16GetServiceHandleEPNS_3svc6HandleEPKcm") __attribute__((weak, visibility("default")));

/* An ldr:ro session of this module's own, bound to the process with
 * AttachProcess. It is not the game's NRO context, so the game can still use
 * nn::ro. It stays open while the process runs. */
static Service s_Ro;

static KaihenCodeWrite s_Ranges[KAIHEN_CODE_WRITE_MAX_RANGES];
static uint8_t s_Payload[KAIHEN_CODE_WRITE_MAX_PAYLOAD];

static Result openRo(void) {
    if (serviceIsActive(&s_Ro))
        return 0;
    if (!nnSmInitialize || !nnSmGetServiceHandle || !nnSmFinalize)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    Result rc = nnSmInitialize();
    if (R_FAILED(rc))
        return rc;
    static const char Name[] = "ldr:ro";
    Handle handle = INVALID_HANDLE;
    rc = nnSmGetServiceHandle(&handle, Name, sizeof(Name) - 1);
    nnSmFinalize();
    if (R_FAILED(rc))
        return rc;
    serviceCreate(&s_Ro, handle);
    rc = kaihenAttachProcess(&s_Ro);
    if (R_FAILED(rc))
        serviceClose(&s_Ro);
    return rc;
}

static Result sendRanges(size_t count, size_t payload_size) {
    if (!count)
        return 0;
    return kaihenWriteCode(&s_Ro, s_Ranges, count, s_Payload, payload_size, NULL);
}

uint32_t exlWriteCode(const ExlCodeWrite* writes, size_t count) {
    Result rc = openRo();
    if (R_FAILED(rc))
        return rc;

    size_t range_count = 0;
    size_t payload_size = 0;
    for (size_t index = 0; index < count; index++) {
        uintptr_t address = writes[index].address;
        const uint8_t* data = (const uint8_t*)writes[index].data;
        size_t remaining = writes[index].size;
        while (remaining) {
            /* A range stays in one page, and so in one memory region. */
            const size_t page_left = 0x1000 - (address & 0xfff);
            const size_t size = remaining < page_left ? remaining : page_left;
            if (range_count == KAIHEN_CODE_WRITE_MAX_RANGES ||
                payload_size + 2 * size > sizeof(s_Payload)) {
                rc = sendRanges(range_count, payload_size);
                if (R_FAILED(rc))
                    return rc;
                range_count = 0;
                payload_size = 0;
            }
            s_Ranges[range_count++] = (KaihenCodeWrite){
                address, (u32)size, KaihenCodeWriteFlag_CheckExpected};
            memcpy(s_Payload + payload_size, (const void*)address, size);
            memcpy(s_Payload + payload_size + size, data, size);
            payload_size += 2 * size;
            address += size;
            data += size;
            remaining -= size;
        }
    }
    return sendRanges(range_count, payload_size);
}

void* exlGetRoService(void) {
    if (R_FAILED(openRo()))
        return NULL;
    return &s_Ro;
}
