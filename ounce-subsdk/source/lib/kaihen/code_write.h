#pragma once

/* Writes to the process's own code through kaiHEN's RO. On Switch 2 a game
 * cannot map its code writable: its kernel capabilities do not allow
 * svcMapProcessMemory. RO's ldr:ro service writes the bytes instead
 * (KaihenRoCommand_WriteCode). This header uses only standard types, so that
 * exlaunch's sources do not see libounce's headers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One range to write: replacement bytes for the code at address. */
typedef struct {
    uintptr_t address;
    const void* data;
    size_t size;
} ExlCodeWrite;

/* Writes the ranges in order. RO first checks that each range still holds
 * the bytes that are there now, so a write never lands on code that changed
 * underneath. A range may cross pages. Returns a Result. */
uint32_t exlWriteCode(const ExlCodeWrite* writes, size_t count);

/* Returns the attached ldr:ro Service* (opaque to C++), opening it if needed. */
void* exlGetRoService(void);

#ifdef __cplusplus
}
#endif
