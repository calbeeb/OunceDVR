#pragma once

#include <common.hpp>
#include <elf.h>

/* TODO: 32-bit support? */
typedef Elf64_Addr Elf_Addr;
typedef Elf64_Rel Elf_Rel;
typedef Elf64_Rela Elf_Rela;
typedef Elf64_Dyn Elf_Dyn;
typedef Elf64_Sym Elf_Sym;
typedef Elf64_Xword Elf_Xword;

#define ELF_R_SYM ELF64_R_SYM
#define ELF_R_TYPE ELF64_R_TYPE
#define ELF_ST_BIND ELF64_ST_BIND
#define ELF_ST_VISIBILITY ELF64_ST_VISIBILITY

#define ARCH_RELATIVE R_AARCH64_RELATIVE
#define ARCH_JUMP_SLOT R_AARCH64_JUMP_SLOT
#define ARCH_GLOB_DAT R_AARCH64_GLOB_DAT
#define ARCH_IS_REL_ABSOLUTE(type) \
    type == R_AARCH64_ABS32 || type == R_AARCH64_ABS64

#include "rtld/ModuleHeader.hpp"
#include "rtld/ModuleObject.hpp"
#include "rtld/ModuleList.hpp"

namespace rtld {

    extern "C" {
        void __rtld_runtime_resolve(void);
        /* Where rtld keeps this module's object (MOD0). */
        extern u8 exl_nx_module_runtime[];
    }
    
    Elf_Addr lookup_global_auto(const char *name);
    typedef Elf_Addr (*lookup_global_t)(const char *);
}

namespace nn::ro::detail {
    extern rtld::ModuleObjectList g_pManualLoadList;
    extern rtld::ModuleObjectList g_pAutoLoadList __attribute__((weak));
    extern bool g_RoDebugFlag;
    /* Switch 2's SDK and rtld do not export it, so it is optional. */
    extern rtld::lookup_global_t g_LookupGlobalManualFunctionPointer __attribute__((weak));
};

namespace rtld {
    namespace ro = nn::ro::detail;
}