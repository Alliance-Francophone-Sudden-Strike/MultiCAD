#pragma once

#include <span>
#ifdef _DEBUG
#include <format>
#endif

#include "KnownGapSites.h"
#include "PatchTypes.h"
#include "util.h"

struct RelocationHandle
{
    struct GapRuntime
    {
        RelocateGapSpec spec;
        uintptr_t newVA{};   // base of the new buffer
        size_t    copied{};  // bytes copied from old -> new
    };
    std::vector<GapRuntime> gaps;
    char* bigBlock{};
};

class MemoryRelocator final
{
public:
    bool apply(const ModuleInfo& mod, const std::span<const RelocateGapSpec>& gaps, RelocationHandle& out)
    {
        if (!mod.valid() || gaps.empty())
            return true;

        uintptr_t textBase = 0;
        size_t textSize = 0;
        if (!findCodeSection(mod, textBase, textSize) || textBase == 0 || textSize == 0)
        {
#ifdef _DEBUG
            OutputDebugStringA("Couldn't find code section.\n");
#endif
            return false;
        }

        out.gaps.clear();
        out.gaps.reserve(gaps.size());

        // Calculate total memory size
        size_t totalSize = 0;
        for (const auto& g : gaps)
            totalSize += g.newSize;

        if (totalSize == 0)
            return true;

        // Allocate the whole memory block. This is done due to the problem of needing continuous memory for some global variables
        out.bigBlock = new char[totalSize];
        if (!out.bigBlock)
            return false;

#ifdef _DEBUG
        OutputDebugStringA(std::format("Allocated one big block of size 0x{:x} at 0x{:x}.\n", totalSize, (uintptr_t)out.bigBlock).c_str());
#endif

        uintptr_t currentBase = reinterpret_cast<uintptr_t>(out.bigBlock);
        size_t currentOffset = 0;
        for (const auto& g : gaps)
        {
            if (g.startOffset == 0)
                continue;

            RelocationHandle::GapRuntime rt{};
            rt.spec = g;

            rt.newVA = currentBase + currentOffset;

#ifdef _DEBUG
            OutputDebugStringA(std::format("Allocated memory 0x{:x} for [0x{:x}; 0x{:x}).\n", rt.newVA, g.startOffset, g.endOffset).c_str());
#endif

            size_t length = (g.endOffset > g.startOffset) ? (g.endOffset - g.startOffset) : 0;
            size_t toCopy = std::min(length, g.newSize);

            if (toCopy)
                std::memcpy(reinterpret_cast<void*>(rt.newVA), reinterpret_cast<const void*>(mod.base + g.startOffset), toCopy);

            rt.copied = toCopy;
            out.gaps.push_back(rt);

            currentOffset += g.newSize;
        }

        // Exclude obviously invalid reloc section
        if (mod.relocSize < 0x100 || !patchByRelocs(mod, textBase, textSize, out))
        {
            if (!patchByKnownSites(mod, textBase, textSize, out) && !patchByScan(mod, textBase, textSize, out))
            {
                revert(out);
                return false;
            }
        }
#ifdef _DEBUG
        OutputDebugStringA(std::format("Dll located on 0x{:x}\n", mod.base).c_str());
#endif

        return true;
    }

    void revert(RelocationHandle& h)
    {
        if (h.bigBlock)
        {
            delete[] h.bigBlock;
            h.bigBlock = nullptr;
        }
        h.gaps.clear();
    }

private:
    static bool findCodeSection(const ModuleInfo& mod, uintptr_t& outBase, size_t& outSize)
    {
        if (!mod.base)
            return false;

        auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod.base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return false;

        auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(mod.base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            return false;

        auto sec = IMAGE_FIRST_SECTION(nt);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        {
            // I'm looking for .text section or section with empty name which is packed
            if (std::memcmp(sec[i].Name, ".text", 5) == 0
                || (std::memcmp(sec[i].Name, "\0\0\0\0\0\0\0\0", 8) == 0)
                || (std::memcmp(sec[i].Name, ".\0\0\0\0\0\0\0", 8) == 0))
            {
                outBase = mod.base + sec[i].VirtualAddress;
                outSize = sec[i].Misc.VirtualSize;
                return true;
            }
        }
        return false;
    }

    static bool inOldGap(uintptr_t addr, uintptr_t modBase, const RelocationHandle& h, size_t& idxOut, uintptr_t& newAddrOut)
    {
        for (size_t i = 0; i < h.gaps.size(); ++i)
        {
            const auto& gap = h.gaps[i];
            const uintptr_t gapStartAddr = modBase + gap.spec.startOffset;
            const uintptr_t gapEndAddr = modBase + gap.spec.endOffset;

            if (addr >= gapStartAddr && addr < gapEndAddr)
            {
                size_t offset = addr - gapStartAddr;
                newAddrOut = gap.newVA + offset;

                idxOut = i;
                return true;
            }
        }
        return false;
    }

    static bool patchByRelocs(const ModuleInfo& mod, uintptr_t textBase, size_t textSize, const RelocationHandle& h)
    {
        size_t patched{ 0 };
        void* textPtr = reinterpret_cast<void*>(textBase);

        DWORD oldProtect{};
        if (!VirtualProtect(textPtr, textSize, PAGE_EXECUTE_READWRITE, &oldProtect))
        {
            return false;
        }

        uint8_t* cursor = reinterpret_cast<uint8_t*>(mod.relocVA);
        uint8_t* relocEnd = cursor + mod.relocSize;

        while (cursor + sizeof(IMAGE_BASE_RELOCATION) <= relocEnd)
        {
            auto block = reinterpret_cast<const IMAGE_BASE_RELOCATION*>(cursor);
            if (block->SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION) || block->VirtualAddress == 0)
                break;

            size_t entryCount = (block->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(WORD);
            const WORD* entries = reinterpret_cast<const WORD*>(cursor + sizeof(IMAGE_BASE_RELOCATION));
            uintptr_t pageVA = mod.base + block->VirtualAddress;

            for (size_t i = 0; i < entryCount; ++i)
            {
                WORD e = entries[i];
                WORD type = e >> 12;
                WORD offset = e & 0x0FFF;

                if (type != IMAGE_REL_BASED_HIGHLOW)
                    continue;

                uintptr_t fixupAddr = pageVA + offset;
                if (fixupAddr < textBase || fixupAddr >= textBase + textSize)
                    continue;

                uint32_t* pVal = reinterpret_cast<uint32_t*>(fixupAddr);
                if (reinterpret_cast<uintptr_t>(pVal + 1) > mod.base + mod.imageSize)
                    continue;

                uintptr_t newPtr = 0;
                size_t idx = 0;

                if (inOldGap(static_cast<uintptr_t>(*pVal), mod.base, h, idx, newPtr))
                {
#ifdef _DEBUG
                    OutputDebugStringA(std::format(
                        "Reloc patch at +0x{:x}: 0x{:08x} -> 0x{:08x}\n",
                        fixupAddr - mod.base, *pVal, (uint32_t)newPtr
                    ).c_str());
#endif

                    * pVal = static_cast<uint32_t>(newPtr);
                    ++patched;

                    FlushInstructionCache(GetCurrentProcess(), pVal, sizeof(uint32_t));
                }
            }

            cursor += block->SizeOfBlock;
        }

        VirtualProtect(textPtr, textSize, oldProtect, &oldProtect);

#ifdef _DEBUG
        OutputDebugStringA(std::format("Patched {} refs via .reloc.\n", patched).c_str());
#endif

        return true;
    }

    // The scan below takes any dword after a known opcode whose value, less
    // the load base, falls in a gap. A constant is not an address, and whether
    // one matches depends on the base: at 0x02010000, `shl ecx,4` at +0x23E43
    // reads as a gap address. The same dll was then patched differently on two
    // machines, and a network game lost its synchronisation. For the SS2 v2.2
    // image the sites are known: each must hold a gap address after a known
    // opcode, or this is another image and the scan runs as before.
    static bool patchByKnownSites(const ModuleInfo& mod, uintptr_t textBase, size_t textSize, const RelocationHandle& h)
    {
        size_t idx{};
        uintptr_t newPtr{};
        for (uint32_t rva : kSs22GapSites)
        {
            const uintptr_t at = mod.base + rva;
            if (at < textBase + 2 || at + sizeof(uint32_t) > textBase + textSize
                || !isPossibleVariablePattern(reinterpret_cast<const uint8_t*>(at))
                || !inOldGap(*reinterpret_cast<const uint32_t*>(at), mod.base, h, idx, newPtr))
                return false;
        }

        DWORD oldProtect{};
        if (!VirtualProtect(reinterpret_cast<void*>(textBase), textSize, PAGE_EXECUTE_READWRITE, &oldProtect))
            return false;
        for (uint32_t rva : kSs22GapSites)
        {
            auto* pVal = reinterpret_cast<uint32_t*>(mod.base + rva);
            inOldGap(*pVal, mod.base, h, idx, newPtr);
            *pVal = static_cast<uint32_t>(newPtr);
        }
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(textBase), textSize);
        VirtualProtect(reinterpret_cast<void*>(textBase), textSize, oldProtect, &oldProtect);

#ifdef _DEBUG
        OutputDebugStringA(std::format("Patched {} known globals.\n", kSs22GapSites.size()).c_str());
#endif
        return true;
    }

    static bool patchByScan(const ModuleInfo& mod, uintptr_t textBase, size_t textSize, const RelocationHandle& h, bool textOnly = true)
    {
        size_t patched = 0;
        uint8_t* cursor = reinterpret_cast<uint8_t*>(textBase);
        uint8_t* end = cursor + textSize;

        DWORD oldProtect{};
        if (!VirtualProtect(cursor, textSize, PAGE_EXECUTE_READWRITE, &oldProtect))
            return false;

        while (cursor + sizeof(uint32_t) <= end)
        {
            uint32_t* pVal = reinterpret_cast<uint32_t*>(cursor);
            uintptr_t oldPtr = *pVal;

            if (oldPtr >= mod.base && oldPtr < mod.base + mod.imageSize && isPossibleVariablePattern((uint8_t*)pVal))
                {
                    uintptr_t newPtr = 0;
                    size_t idx = 0;

                    if (inOldGap(oldPtr, mod.base, h, idx, newPtr))
                    {
#ifdef _DEBUG
                        OutputDebugStringA(std::format(
                            "Global patch at +0x{:x}: 0x{:08x} -> 0x{:08x}\n",
                            reinterpret_cast<uintptr_t>(pVal) - mod.base, oldPtr, (uint32_t)newPtr
                        ).c_str());
#endif

                        * pVal = static_cast<uint32_t>(newPtr);
                        FlushInstructionCache(GetCurrentProcess(), pVal, sizeof(uint32_t));
                        ++patched;
                        cursor += 4;
                    }
                }

            cursor += 1;
        }

        VirtualProtect(reinterpret_cast<void*>(textBase), textSize, oldProtect, &oldProtect);

#ifdef _DEBUG
        if (patched)
            OutputDebugStringA(std::format("Patched {} globals by scanning.\n", patched).c_str());
        else
            OutputDebugStringA("[Critical] Check that the DLL is identified as packed since there is 0 patched global variables. Check output of IsPackedModule method.\n");
#endif

        return true;
    }

    static bool isPossibleVariablePattern(const uint8_t* instr)
    {
        const uint8_t* opcode = instr - 2;
        uint8_t b0 = opcode[0];
        uint8_t b1 = opcode[1];

        if (b1 == 0xB6 || b1 == 0xB9 || b1 == 0xBD || b1 == 0xA1 || b1 == 0xA3)
            return true;

        // This list should be expanded if needed
        uint16_t pattern = (b0 << 8) | b1;
        switch (pattern) {
        case 0xC705:
        case 0x8B0D:
        case 0x890D:
        case 0x8915:
        case 0x8B15:
        case 0x242C:
        case 0x8C2E:
        case 0x8935:
        case 0x8B35:
        case 0x0C95:
        case 0x0495:
        case 0x10BD:
        case 0x57BD:
        case 0x00BF:
        case 0x80BF:
        case 0xC0BF:
        case 0x81C5:
        case 0x81C6:
        case 0x81FD:
            return true;
        default:
            return false;
        }
    }
};
