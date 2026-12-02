#pragma once

#include <common.hpp>

namespace exl::util {

    /* A writable view of code or read-only data. On Switch 2 a game cannot
     * map its own code writable, so the view is a copy: writes go to the
     * copy, and Flush sends the bytes that differ from the original to
     * kaiHEN's RO, which writes them (lib/kaihen/code_write.h). The
     * destructor flushes as well. */
    class RwPages {
        NON_COPYABLE(RwPages);
        NON_MOVEABLE(RwPages);

        public:
            /* The largest range whose copy the object holds itself. */
            static constexpr size_t InlineSize = 0x40;

        private:
            uintptr_t m_Ro = 0;
            size_t m_Size = 0;
            u8* m_Rw = nullptr;
            alignas(8) u8 m_Inline[InlineSize];

        public:
            /* A range of at most InlineSize bytes, copied into the object. */
            RwPages(uintptr_t ro, size_t size);
            /* A range copied into storage of size bytes that the caller owns. */
            RwPages(uintptr_t ro, size_t size, void* storage);

            void Flush() const;

            inline uintptr_t GetRo() const { return m_Ro; }
            inline uintptr_t GetRw() const { return reinterpret_cast<uintptr_t>(m_Rw); }
            inline uintptr_t GetSize() const { return m_Size; }

            ~RwPages();
    };
};
