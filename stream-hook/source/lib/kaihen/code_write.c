#include "code_write.h"

#include <kaihen.h>
#include <string.h>

/* The game SDK's SM client. A process can hold one sm: connection at a
 * time, and the SDK holds it, so the module asks SM through the SDK. */
extern Result nnSmInitialize(void) __asm__("_ZN2nn2sm10InitializeEv");
extern void nnSmFinalize(void) __asm__("_ZN2nn2sm8FinalizeEv");
extern Result nnSmGetServiceHandle(Handle* out, const char* name, size_t length)
    __asm__("_ZN2nn2sm16GetServiceHandleEPNS_3svc6HandleEPKcm");

/* An ldr:ro session of this module's own, bound to the process with
 * AttachProcess. It is not the game's NRO context, so the game can still use
 * nn::ro. It stays open while the process runs. */
static Service s_Ro;

static KaihenCodeWrite s_Ranges[KAIHEN_CODE_WRITE_MAX_RANGES];
static uint8_t s_Payload[KAIHEN_CODE_WRITE_MAX_PAYLOAD];

static Result openRo(void) {
    if (serviceIsActive(&s_Ro))
        return 0;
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
