#include "../tray-core.h"

void expect(bool value, const wchar_t* operation) {
    if (!value) fail(operation, ERROR_INVALID_DATA);
}

int main() {
    try {
        const Patcher patcher;
        const Sha256 sha;
        const auto disk = patcher.readDwmCore();
        const auto plan = dwmOverlays::locate(disk, sha);
        if (!plan.functionRva) {
            puts("SKIP: No relocatable overlay fingerprint fixture on this PC.");
            return 0;
        }
        const dwmOverlays::Image image(disk);
        const auto raw = [&](DWORD rva) { return static_cast<size_t>(image.at(rva, 1) - disk.data()); };
        auto changed = disk;
        for (const auto& s : image.sections) {
            if (std::memcmp(s.Name, ".rsrc\0\0", 8) != 0) continue;
            changed[s.PointerToRawData] ^= 1;
        }
        expect(static_cast<bool>(dwmOverlays::locate(changed, sha)), L"Accept unrelated resource/version changes");

        changed = disk;
        changed[raw(plan.functionRva + 0x18)] ^= 1;
        expect(!dwmOverlays::locate(changed, sha), L"Reject changed stack/code layout");
        changed = disk;
        const LONG wrong = 0;
        std::memcpy(changed.data() + raw(plan.functionRva + 0x497), &wrong, sizeof(wrong));
        expect(!dwmOverlays::locate(changed, sha), L"Reject changed CFG call target");

        changed = disk;
        bool editedInterface = false;
        for (DWORD off = 0; off + 64 <= image.data.Misc.VirtualSize; off += 8) {
            const auto tableRva = image.data.VirtualAddress + off;
            const auto tableBytes = image.at(tableRva, 64);
            if (!tableBytes) break;
            const auto pixel = dwmShaders::read<ULONGLONG>(tableBytes + 24);
            const auto base = image.nt.OptionalHeader.ImageBase;
            if (pixel < base || pixel - base >= image.nt.OptionalHeader.SizeOfImage) continue;
            const auto method = static_cast<DWORD>(pixel - base);
            const auto thunk = image.at(method, 12);
            if (!thunk || thunk[0] != 0x48 || thunk[7] != 0xe9) continue;
            if (!dwmOverlays::fingerprint(image, image.relative(method + 7, 1, 5), dwmOverlays::pixelSize,
                    dwmOverlays::pixelHash, dwmOverlays::pixelRelocations, ARRAYSIZE(dwmOverlays::pixelRelocations), sha)) continue;
            std::memcpy(changed.data() + raw(tableRva) + 56, &pixel, sizeof(pixel));
            editedInterface = true;
            break;
        }
        expect(editedInterface && !dwmOverlays::locate(changed, sha), L"Reject changed swap-chain protection vtable slot");

        const auto directory = image.nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        const auto table = raw(directory.VirtualAddress);
        const auto count = directory.Size / sizeof(RUNTIME_FUNCTION);
        RUNTIME_FUNCTION target{};
        size_t targetIndex = 0;
        for (DWORD i = 0; i < count; ++i) {
            const auto entry = dwmShaders::read<RUNTIME_FUNCTION>(disk.data() + table + i * sizeof(RUNTIME_FUNCTION));
            if (entry.BeginAddress == plan.functionRva) { target = entry; targetIndex = i; }
        }
        expect(target.BeginAddress == plan.functionRva, L"Find fixture runtime function");
        changed = disk;
        std::memcpy(changed.data() + table + (targetIndex ? 0 : 1) * sizeof(target), &target, sizeof(target));
        expect(!dwmOverlays::locate(changed, sha), L"Reject ambiguous function matches");
        changed = disk;
        changed[raw(target.UnwindData) + 4] ^= 1;
        expect(!dwmOverlays::locate(changed, sha), L"Reject changed unwind layout");

        // Synthetic PE fixture only: move the function, preserving every external target.
        // No code from this modified image is loaded or executed.
        changed = disk;
        const DWORD destination = image.text.VirtualAddress;
        const auto delta = static_cast<long long>(destination) - target.BeginAddress;
        std::vector<Byte> function(image.at(target.BeginAddress, dwmOverlays::candidateSize),
                                  image.at(target.BeginAddress, dwmOverlays::candidateSize) + dwmOverlays::candidateSize);
        for (const auto off : dwmOverlays::candidateRelocations) {
            const auto value = static_cast<LONG>(static_cast<long long>(dwmShaders::read<LONG>(function.data() + off)) - delta);
            std::memcpy(function.data() + off, &value, sizeof(value));
        }
        std::copy(function.begin(), function.end(), changed.begin() + raw(destination));
        target.BeginAddress = destination;
        target.EndAddress = destination + dwmOverlays::candidateSize;
        std::vector<RUNTIME_FUNCTION> entries;
        for (DWORD i = 0; i < count; ++i) {
            const auto entry = dwmShaders::read<RUNTIME_FUNCTION>(disk.data() + table + i * sizeof(RUNTIME_FUNCTION));
            if (i != targetIndex && (entry.EndAddress <= target.BeginAddress || entry.BeginAddress >= target.EndAddress))
                entries.push_back(entry);
        }
        entries.push_back(target);
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.BeginAddress < b.BeginAddress; });
        std::memcpy(changed.data() + table, entries.data(), entries.size() * sizeof(RUNTIME_FUNCTION));
        const auto header = dwmShaders::read<IMAGE_DOS_HEADER>(changed.data());
        const auto sizeField = header.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
            offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) + IMAGE_DIRECTORY_ENTRY_EXCEPTION * sizeof(IMAGE_DATA_DIRECTORY) +
            offsetof(IMAGE_DATA_DIRECTORY, Size);
        const auto bytes = static_cast<DWORD>(entries.size() * sizeof(RUNTIME_FUNCTION));
        std::memcpy(changed.data() + sizeField, &bytes, sizeof(bytes));
        const auto moved = dwmOverlays::locate(changed, sha);
        expect(moved.functionRva == destination && moved.edits.size() == plan.edits.size(), L"Accept relocated function/calls");
        for (const auto& edit : moved.edits)
            std::copy(edit.bytes.begin(), edit.bytes.end(), changed.begin() + raw(edit.offset));
        const dwmOverlays::Image shifted(changed);
        expect(shifted.guard(shifted.relative(moved.edits[1].offset + 0x17, 1, 5)), L"Rebuild relocated CFG call");
        puts("Overlay fingerprints passed: resource changes and relocated code accepted; code/unwind/CFG changes and ambiguity rejected.");
        return 0;
    } catch (const Failure& error) {
        fwprintf(stderr, L"%ls: 0x%08lx\n", error.operation, error.code);
    }
    return 1;
}
