#pragma once

using dwmShaders::read;

struct Image {
    const std::vector<Byte>& disk;
    IMAGE_NT_HEADERS64 nt{};
    IMAGE_SECTION_HEADER text{}, data{};
    std::vector<IMAGE_SECTION_HEADER> sections;
    bool valid = false;

    explicit Image(const std::vector<Byte>& bytes) : disk(bytes) {
        if (disk.size() < sizeof(IMAGE_DOS_HEADER)) return;
        const auto dos = read<IMAGE_DOS_HEADER>(disk.data());
        if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0) return;
        const auto off = static_cast<size_t>(dos.e_lfanew);
        if (off > disk.size() || sizeof(nt) > disk.size() - off) return;
        nt = read<IMAGE_NT_HEADERS64>(disk.data() + off);
        if (nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
            nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
            nt.FileHeader.SizeOfOptionalHeader != sizeof(IMAGE_OPTIONAL_HEADER64) ||
            nt.OptionalHeader.NumberOfRvaAndSizes < IMAGE_NUMBEROF_DIRECTORY_ENTRIES) return;
        const auto table = off + sizeof(nt);
        if (nt.FileHeader.NumberOfSections > (disk.size() - table) / sizeof(IMAGE_SECTION_HEADER)) return;
        for (unsigned i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
            const auto s = read<IMAGE_SECTION_HEADER>(disk.data() + table + i * sizeof(IMAGE_SECTION_HEADER));
            if (s.PointerToRawData > disk.size() || s.SizeOfRawData > disk.size() - s.PointerToRawData ||
                s.VirtualAddress > nt.OptionalHeader.SizeOfImage ||
                s.Misc.VirtualSize > nt.OptionalHeader.SizeOfImage - s.VirtualAddress) return;
            sections.push_back(s);
            if (std::memcmp(s.Name, ".text\0\0", 8) == 0) text = s;
            if (std::memcmp(s.Name, ".rdata\0", 8) == 0) data = s;
        }
        constexpr DWORD flags = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE;
        valid = text.Misc.VirtualSize && text.Misc.VirtualSize <= text.SizeOfRawData &&
            (text.Characteristics & flags) == (IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE) &&
            data.SizeOfRawData && (data.Characteristics & flags) == IMAGE_SCN_MEM_READ;
    }

    const Byte* at(DWORD rva, size_t size) const {
        for (const auto& s : sections) {
            if (rva < s.VirtualAddress) continue;
            const auto off = rva - s.VirtualAddress;
            if (off <= s.SizeOfRawData && size <= s.SizeOfRawData - off)
                return disk.data() + s.PointerToRawData + off;
        }
        return nullptr;
    }

    bool code(DWORD rva, size_t size) const {
        return rva >= text.VirtualAddress && rva - text.VirtualAddress <= text.Misc.VirtualSize &&
            size <= text.Misc.VirtualSize - (rva - text.VirtualAddress);
    }

    bool executable(DWORD rva, size_t size) const {
        for (const auto& section : sections) {
            if ((section.Characteristics & (IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE)) !=
                    (IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE) || rva < section.VirtualAddress) continue;
            const auto off = rva - section.VirtualAddress;
            if (off <= section.Misc.VirtualSize && size <= section.Misc.VirtualSize - off) return at(rva, size) != nullptr;
        }
        return false;
    }

    DWORD relative(DWORD rva, unsigned operand, unsigned length) const {
        const auto p = at(rva, length);
        if (!p || operand + sizeof(LONG) > length) return 0;
        const auto target = static_cast<long long>(rva) + length + read<LONG>(p + operand);
        return target > 0 && target < nt.OptionalHeader.SizeOfImage ? static_cast<DWORD>(target) : 0;
    }

    bool relocationFreeText() const {
        const auto d = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
        const auto p = at(d.VirtualAddress, d.Size);
        if (!d.Size) return true;
        if (!p) return false;
        size_t off = 0;
        while (off < d.Size) {
            if (d.Size - off < sizeof(IMAGE_BASE_RELOCATION)) return false;
            const auto block = read<IMAGE_BASE_RELOCATION>(p + off);
            if (block.SizeOfBlock < sizeof(block) || block.SizeOfBlock > d.Size - off ||
                (block.SizeOfBlock - sizeof(block)) % sizeof(WORD)) return false;
            for (size_t i = sizeof(block); i < block.SizeOfBlock; i += sizeof(WORD)) {
                const auto entry = read<WORD>(p + off + i);
                const auto target = static_cast<ULONGLONG>(block.VirtualAddress) + (entry & 0xfff);
                if ((entry >> 12) && target >= text.VirtualAddress &&
                    target < static_cast<ULONGLONG>(text.VirtualAddress) + text.Misc.VirtualSize) return false;
            }
            off += block.SizeOfBlock;
        }
        return true;
    }

    bool guard(DWORD rva) const {
        // Accept only direct jump thunks ending at the image's actual CFG dispatch pointer.
        for (unsigned depth = 0; depth < 4; ++depth) {
            const auto p = at(rva, 6);
            if (!p || !executable(rva, 6)) return false;
            if (p[0] == 0xe9) { rva = relative(rva, 1, 5); continue; }
            if (p[0] != 0xff || p[1] != 0x25) return false;
            const auto cfg = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG];
            constexpr size_t field = offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, GuardCFDispatchFunctionPointer);
            const auto config = at(cfg.VirtualAddress, field + sizeof(ULONGLONG));
            return config && cfg.Size >= field + sizeof(ULONGLONG) &&
                read<ULONGLONG>(config + field) == nt.OptionalHeader.ImageBase + relative(rva, 2, 6);
        }
        return false;
    }
};

inline bool fingerprint(const Image& image, DWORD rva, DWORD size, const Digest& expected,
                        const DWORD* relocations, size_t count, const Sha256& sha) {
    const auto bytes = image.at(rva, size);
    if (!bytes) return false;
    std::vector<Byte> normalized(bytes, bytes + size);
    for (size_t i = 0; i < count; ++i) {
        if (relocations[i] > size || sizeof(LONG) > size - relocations[i]) return false;
        std::fill_n(normalized.begin() + relocations[i], sizeof(LONG), Byte{});
    }
    return sha(normalized) == expected;
}

inline bool bitmapInterface(const Image& image, const Sha256& sha) {
    // Bind the added +0x38 virtual call to the known bitmap interface, not just a caller pattern.
    bool foundDirect = false, foundSwapChain = false;
    const auto resolve = [&](DWORD rva, bool& adjusted) {
        const Byte adjustor[]{0x48,0x81,0xe9,0x00,0x01,0x00,0x00,0xe9};
        const auto p = image.at(rva, 12);
        adjusted = p && image.executable(rva, 12) && std::memcmp(p, adjustor, sizeof(adjustor)) == 0;
        return adjusted ? image.relative(rva + 7, 1, 5) : rva;
    };
    const auto start = image.data.VirtualAddress;
    const auto size = (std::min)(image.data.Misc.VirtualSize, image.data.SizeOfRawData);
    for (DWORD off = 0; off + 8 * sizeof(ULONGLONG) <= size; off += sizeof(ULONGLONG)) {
        const auto table = image.at(start + off, 8 * sizeof(ULONGLONG));
        const auto pixel = read<ULONGLONG>(table + 3 * sizeof(ULONGLONG));
        const auto protection = read<ULONGLONG>(table + 7 * sizeof(ULONGLONG));
        const auto base = image.nt.OptionalHeader.ImageBase;
        if (pixel < base || pixel - base >= image.nt.OptionalHeader.SizeOfImage ||
            protection < base || protection - base >= image.nt.OptionalHeader.SizeOfImage) continue;
        bool pixelAdjusted = false, protectedAdjusted = false;
        const auto method = resolve(static_cast<DWORD>(pixel - base), pixelAdjusted);
        if (!image.code(method, pixelSize) || !fingerprint(image, method, pixelSize, pixelHash,
                pixelRelocations, ARRAYSIZE(pixelRelocations), sha)) continue;
        const auto protectedMethod = resolve(static_cast<DWORD>(protection - base), protectedAdjusted);
        if (pixelAdjusted != protectedAdjusted || !image.guard(image.relative(method + 38, 1, 5)) ||
            !image.code(protectedMethod, protectedSize) ||
            !fingerprint(image, protectedMethod, protectedSize, protectedHash,
                         nullptr, 0, sha)) return false;
        foundDirect |= !pixelAdjusted;
        foundSwapChain |= pixelAdjusted;
    }
    return foundDirect && foundSwapChain;
}

struct Code {
    DWORD rva;
    std::vector<Byte> bytes;
    void emit(std::initializer_list<Byte> data) { bytes.insert(bytes.end(), data); }
    void branch(std::initializer_list<Byte> opcode, DWORD target) {
        emit(opcode);
        const auto displacement = static_cast<long long>(target) - rva -
            static_cast<long long>(bytes.size()) - static_cast<long long>(sizeof(LONG));
        if (displacement < (std::numeric_limits<LONG>::min)() ||
            displacement > (std::numeric_limits<LONG>::max)()) fail(L"DWM overlay branch range", ERROR_INVALID_DATA);
        const auto value = static_cast<LONG>(displacement);
        const auto p = reinterpret_cast<const Byte*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(value));
    }
};

inline std::vector<Edit> layoutEdits(const Image& image, DWORD function) {
    constexpr DWORD geometryBegin = 0x162, geometryEnd = 0x33c, candidateBegin = 0x474, candidateEnd = 0x4c0;
    const auto before = image.at(function + geometryBegin, geometryEnd - geometryBegin);
    const Byte scratch[]{0xf3,0x0f,0x11,0x45,0x80,0x8b,0x45,0x80};
    std::vector<Byte> geometry;
    unsigned count = 0;
    for (DWORD i = 0; i < geometryEnd - geometryBegin;) {
        if (geometryEnd - geometryBegin - i >= sizeof(scratch) &&
            std::memcmp(before + i, scratch, sizeof(scratch)) == 0) {
            // A bitwise XMM->GPR move replaces a scratch store/load; retain its final stack value.
            geometry.insert(geometry.end(), {0x66,0x0f,0x7e,0xc0});
            if (++count == 12) geometry.insert(geometry.end(), {0x89,0x45,0x80});
            i += sizeof(scratch);
        } else geometry.push_back(before[i++]);
    }
    if (count != 12 || geometry.size() + 45 != geometryEnd - geometryBegin) return {};
    const auto guard = image.relative(function + 0x496, 1, 5);
    const auto hardware = image.relative(function + 0x4b3, 1, 5);
    const auto exit = image.relative(function + 0x479, 2, 6);
    const auto continuation = function + candidateEnd;
    Code stub{function + geometryEnd - 43, {}};
    stub.emit({0x83,0xbd,0xac,0x01,0x00,0x00,0x00,0x75,0x1d,0x83,0x7d,0x20,0x00,0x7e,0x17});
    stub.emit({0x48,0x89,0xf1,0x48,0x8b,0x06,0x48,0x8b,0x40,0x38});
    stub.branch({0xe8}, guard);
    stub.emit({0x84,0xc0});
    stub.branch({0x0f,0x84}, exit);
    stub.branch({0xe9}, continuation);
    if (stub.bytes.size() != 43) return {};
    geometry.insert(geometry.end(), {0xeb,0x2b});
    geometry.insert(geometry.end(), stub.bytes.begin(), stub.bytes.end());

    Code candidate{function + candidateBegin, {}};
    candidate.emit({0x48,0x8b,0x4d,0x10,0x48,0x39,0x08});
    candidate.branch({0x0f,0x85}, exit);
    candidate.emit({0x4c,0x89,0xe1,0x48,0x8b,0x01,0x48,0x8b,0x40,0x38});
    candidate.branch({0xe8}, guard);
    candidate.emit({0x84,0xc0});
    candidate.branch({0x0f,0x84}, stub.rva);
    candidate.emit({0x4c,0x89,0xe1,0x48,0x8b,0x01,0x48,0x8b,0x40,0x28});
    candidate.branch({0xe8}, guard);
    candidate.emit({0x48,0x8d,0x48,0x10});
    candidate.branch({0xe8}, hardware);
    candidate.emit({0x84,0xc0});
    candidate.branch({0x0f,0x85}, exit);
    if (candidate.bytes.size() > candidateEnd - candidateBegin) return {};
    candidate.bytes.resize(candidateEnd - candidateBegin, 0x90);
    return {{function + geometryBegin, std::move(geometry)}, {candidate.rva, std::move(candidate.bytes)}};
}

inline Plan makePlan(const Image& image, const Sha256& sha, std::vector<Edit> edits, DWORD function = 0) {
    if (edits.empty() || !image.relocationFreeText()) return {};
    Plan plan{image.nt.OptionalHeader.SizeOfImage, image.text.VirtualAddress, image.text.Misc.VirtualSize,
              function, {}, {}, std::move(edits)};
    const auto p = image.at(plan.textRva, plan.textSize);
    std::vector<Byte> text(p, p + plan.textSize);
    plan.nativeHash = sha(text);
    for (const auto& edit : plan.edits) {
        if (!image.code(edit.offset, edit.bytes.size())) return {};
        std::copy(edit.bytes.begin(), edit.bytes.end(), text.begin() + edit.offset - plan.textRva);
    }
    plan.compositedHash = sha(text);
    return plan;
}

inline Plan locate(const std::vector<Byte>& disk, const Sha256& sha) {
    const Image image(disk);
    if (!image.valid) return {};
    if (disk.size() == legacy::fileSize && sha(disk) == legacy::diskHash) {
        std::vector<Edit> edits;
        for (const auto& edit : legacy::edits) edits.push_back({edit.offset, {edit.bytes, edit.bytes + edit.size}});
        auto plan = makePlan(image, sha, std::move(edits));
        return plan.nativeHash == legacy::nativeHash && plan.compositedHash == legacy::compositedHash ? plan : Plan{};
    }
    const auto directory = image.nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    const auto entries = image.at(directory.VirtualAddress, directory.Size);
    if (!entries || directory.Size % sizeof(RUNTIME_FUNCTION)) return {};
    DWORD match = 0;
    for (DWORD i = 0; i < directory.Size / sizeof(RUNTIME_FUNCTION); ++i) {
        const auto entry = read<RUNTIME_FUNCTION>(entries + i * sizeof(RUNTIME_FUNCTION));
        if (entry.EndAddress < entry.BeginAddress || entry.EndAddress - entry.BeginAddress != candidateSize ||
            !image.code(entry.BeginAddress, candidateSize)) continue;
        if (!fingerprint(image, entry.BeginAddress, candidateSize, candidateHash,
                         candidateRelocations, ARRAYSIZE(candidateRelocations), sha)) continue;
        if (match || !fingerprint(image, entry.UnwindData, unwindSize, unwindHash,
                                  unwindRelocations, ARRAYSIZE(unwindRelocations), sha)) return {};
        match = entry.BeginAddress;
    }
    if (!match || !image.guard(image.relative(match + 0x496, 1, 5)) ||
        !image.guard(image.relative(match + 0x4aa, 1, 5)) ||
        !fingerprint(image, image.relative(match + 0x4b3, 1, 5), hardwareSize, hardwareHash,
                     hardwareRelocations, ARRAYSIZE(hardwareRelocations), sha) || !bitmapInterface(image, sha)) return {};
    // Rebuild all new relative branches from this image; no fixed DLL RVA or version comparison.
    return makePlan(image, sha, layoutEdits(image, match), match);
}
