#include "../tray-core.h"

void expect(bool value, const wchar_t* operation) {
    if (!value) fail(operation, ERROR_INVALID_DATA);
}

int wmain(int argc, wchar_t** argv) {
    try {
        PROCESS_MITIGATION_CONTROL_FLOW_GUARD_POLICY cfg{};
        expect(GetProcessMitigationPolicy(GetCurrentProcess(), ProcessControlFlowGuardPolicy,
                                          &cfg, sizeof(cfg)) != FALSE && cfg.EnableControlFlowGuard,
               L"Build the overlay image test with /guard:cf");
        const Patcher patcher;
        const Sha256 sha;
        const auto disk = patcher.readDwmCore();
        const auto overlays = dwmOverlays::locate(disk, sha);
        if (!overlays) {
            puts("SKIP: The installed dwmcore.dll does not have a verified overlay profile.");
            return 0;
        }

        if (argc == 3 && std::wcscmp(argv[1], L"--dump-plan") == 0) {
            std::ofstream output(std::filesystem::path{argv[2]}, std::ios::binary);
            output << "{\"functionRva\":" << overlays.functionRva << ",\"imageSize\":" << overlays.imageSize
                   << ",\"edits\":[";
            const auto hex = [](const std::vector<Byte>& bytes) {
                std::string value;
                constexpr char digits[] = "0123456789abcdef";
                for (const auto b : bytes) { value += digits[b >> 4]; value += digits[b & 15]; }
                return value;
            };
            const dwmOverlays::Image image(disk);
            for (size_t i = 0; i < overlays.edits.size(); ++i) {
                const auto& edit = overlays.edits[i];
                const auto before = image.at(edit.offset, edit.bytes.size());
                if (i) output << ',';
                output << "{\"rva\":" << edit.offset << ",\"before\":\""
                       << hex({before, before + edit.bytes.size()}) << "\",\"after\":\"" << hex(edit.bytes) << "\"}";
            }
            output << "]}";
            expect(static_cast<bool>(output), L"Write overlay plan fixture");
        }

        // Treat the system DLL as an image fixture. Do not load it as a module,
        // run any of its code, or open the real DWM process.
        const Handle file(CreateFileW(patcher.dll.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (file.value == INVALID_HANDLE_VALUE) fail(L"Open image fixture");
        const Handle mapping(CreateFileMappingW(file, nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
        if (!mapping.value) fail(L"Create image fixture mapping");
        struct ImageView {
            const void* ptr;
            ~ImageView() { if (ptr) UnmapViewOfFile(ptr); }
        } view{MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)};
        if (!view.ptr) fail(L"Map image fixture");
        const Module module{reinterpret_cast<ULONG_PTR>(view.ptr), overlays.imageSize};
        const HANDLE process = GetCurrentProcess();
        const auto plan = dwmShaders::locate(disk, sha);

        expect(stateOf(process, module, sha, plan) == Mode::Srgb, L"Initial shader state");
        expect(dwmOverlays::inspect(process, module, sha, overlays) == dwmOverlays::State::Native,
               L"Initial overlay state");

        auto rejected = plan;
        rejected.regions.front().hash[index(Mode::Gamma22)][0] ^= 1;
        bool rolledBack = false;
        try {
            patch(process, module, sha, rejected, Mode::Gamma22, &overlays);
        } catch (const Failure& error) {
            rolledBack = std::wcscmp(error.operation, L"Patched shader library verification") == 0;
        }
        expect(rolledBack, L"Induced verification failure");
        expect(stateOf(process, module, sha, plan) == Mode::Srgb, L"Shader rollback");
        expect(dwmOverlays::inspect(process, module, sha, overlays) == dwmOverlays::State::Native,
               L"Overlay rollback");

        patch(process, module, sha, plan, Mode::Gamma22, &overlays);
        expect(stateOf(process, module, sha, plan) == Mode::Gamma22, L"Committed shader state");
        expect(dwmOverlays::inspect(process, module, sha, overlays) == dwmOverlays::State::Composited,
               L"Committed overlay state");
        for (const auto& edit : overlays.edits) {
            MEMORY_BASIC_INFORMATION page{};
            expect(VirtualQueryEx(process, reinterpret_cast<void*>(module.address + edit.offset),
                                  &page, sizeof(page)) != 0 && page.Protect == PAGE_EXECUTE_READ,
                   L"Overlay code protection restored");
        }
        expect(sha(patcher.readDwmCore()) == sha(disk), L"Fixture file unchanged");
        puts("Overlay image checks passed: combined patch, rollback and protection restore.");
        return 0;
    } catch (const Failure& error) {
        fwprintf(stderr, L"%ls: 0x%08lx\n", error.operation, error.code);
    } catch (...) {
        fputs("Unexpected overlay image test failure.\n", stderr);
    }
    return 1;
}
