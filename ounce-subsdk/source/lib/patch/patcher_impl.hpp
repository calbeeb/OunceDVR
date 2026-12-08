#pragma once

#include <lib/util/sys/rw_pages.hpp>
#include <lib/util/sys/mem_layout.hpp>
#include <lib/util/sys/modules.hpp>
#include <lib/util/typed_storage.hpp>
#include <program/setting.hpp>
#include <array>

namespace exl::patch {

    namespace impl {
        /* Patches are made in writable copies of the main module's pages
         * (util::RwPages), taken when a patch first touches a page. Commit
         * writes the changes through kaiHEN's RO and drops the copies. */
        class PatchPages {
            private:
            static constexpr size_t PageCount = setting::PatchPageCount;

            uintptr_t m_Start = 0;
            uintptr_t m_End = 0;
            std::array<util::TypedStorage<util::RwPages>, PageCount> m_Pages;
            std::array<uintptr_t, PageCount> m_PageAddresses {};
            alignas(PAGE_SIZE) std::array<std::array<u8, PAGE_SIZE>, PageCount> m_Copies;
            size_t m_Count = 0;

            public:
            inline void Initialize() {
                auto& mod = util::GetMainModuleInfo();
                m_Start = mod.m_Total.m_Start;
                m_End = mod.m_Rodata.GetEnd();
            }

            inline uintptr_t GetStart() const { return m_Start; }

            /* The writable copy of size bytes at address, which lie in one
             * page of the main module's text or read-only data. */
            inline u8* Get(uintptr_t address, size_t size) {
                const uintptr_t page = ALIGN_DOWN(address, PAGE_SIZE);
                EXL_ABORT_UNLESS(m_Start <= address && address + size <= m_End);
                EXL_ABORT_UNLESS(address + size <= page + PAGE_SIZE);

                size_t index = 0;
                while (index < m_Count && m_PageAddresses[index] != page)
                    index++;
                if (index == m_Count) {
                    if (m_Count == PageCount)
                        Commit();
                    index = m_Count++;
                    m_PageAddresses[index] = page;
                    util::ConstructAt(m_Pages[index], page, PAGE_SIZE, m_Copies[index].data());
                }
                return reinterpret_cast<u8*>(util::GetReference(m_Pages[index]).GetRw()) + (address - page);
            }

            /* Writes the changes and drops the copies. */
            inline void Commit() {
                for (size_t index = 0; index < m_Count; index++)
                    util::DestroyAt(m_Pages[index]);
                m_Count = 0;
            }
        };

        /* Constructed in InitPatcherImpl: exl_init runs before the static
         * constructors, which would reset a plain object. */
        inline util::TypedStorage<PatchPages> s_PatchPagesStorage;

        [[gnu::const]] inline PatchPages& GetPatchPages() { return util::GetReference(s_PatchPagesStorage); }

        inline void InitPatcherImpl() {
            util::ConstructAt(s_PatchPagesStorage);
            GetPatchPages().Initialize();
        }
    };

    class PatcherImpl {
        protected:

        template<typename T>
        inline T& At(const uintptr_t offset) {
            return *reinterpret_cast<T*>(impl::GetPatchPages().Get(RoFromAddr(offset), sizeof(T)));
        }

        /* Writes the patches made so far. */
        inline void Commit() {
            impl::GetPatchPages().Commit();
        }

        public:
        inline uintptr_t AddrFromRo(uintptr_t ro) const { return ro - impl::GetPatchPages().GetStart(); }
        inline uintptr_t RoFromAddr(uintptr_t addr) const { return impl::GetPatchPages().GetStart() + addr; }
        inline ptrdiff_t AddrFromRoPointer(void* ptr) const { return AddrFromRo(reinterpret_cast<uintptr_t>(ptr)); }
    };
}
