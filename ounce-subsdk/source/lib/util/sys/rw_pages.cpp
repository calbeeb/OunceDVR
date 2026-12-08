#include "rw_pages.hpp"

#include <lib/kaihen/code_write.h>
#include <cstring>

namespace exl::util {

    RwPages::RwPages(uintptr_t ro, size_t size) : m_Ro(ro), m_Size(size), m_Rw(m_Inline) {
        EXL_ABORT_UNLESS(size <= InlineSize);
        std::memcpy(m_Rw, reinterpret_cast<const void*>(ro), size);
    }

    RwPages::RwPages(uintptr_t ro, size_t size, void* storage)
        : m_Ro(ro), m_Size(size), m_Rw(static_cast<u8*>(storage)) {
        std::memcpy(m_Rw, reinterpret_cast<const void*>(ro), size);
    }

    void RwPages::Flush() const {
        /* Runs of changed bytes, joined when they are close, so that a
         * patched instruction sequence goes in one range. */
        static constexpr size_t JoinGap = 16;
        static constexpr size_t MaxWrites = 16;
        const u8* ro = reinterpret_cast<const u8*>(m_Ro);

        ExlCodeWrite writes[MaxWrites];
        size_t count = 0;
        size_t offset = 0;
        while (offset < m_Size) {
            if (ro[offset] == m_Rw[offset]) {
                offset++;
                continue;
            }
            size_t end = offset + 1;
            size_t same = 0;
            while (end < m_Size && same < JoinGap) {
                same = ro[end] == m_Rw[end] ? same + 1 : 0;
                end++;
            }
            end -= same;
            if (count == MaxWrites) {
                if (R_FAILED(exlWriteCode(writes, count)))
                    return;
                count = 0;
            }
            writes[count++] = { m_Ro + offset, m_Rw + offset, end - offset };
            offset = end;
        }
        if (count)
            (void)exlWriteCode(writes, count);
    }

    RwPages::~RwPages() {
        Flush();
    }
};
