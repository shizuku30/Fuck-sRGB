#include "../tray-core.h"

void expect(bool value, const wchar_t* operation) {
    if (!value) fail(operation, ERROR_INVALID_DATA);
}

int wmain() {
    try {
        PROCESS_MITIGATION_CONTROL_FLOW_GUARD_POLICY cfg{};
        expect(GetProcessMitigationPolicy(GetCurrentProcess(), ProcessControlFlowGuardPolicy,
                                          &cfg, sizeof(cfg)) != FALSE && cfg.EnableControlFlowGuard,
               L"Build the overlay image test with /guard:cf");
        const Patcher patcher;
        const Sha256 sha;
        const auto disk = patcher.readDwmCore();
        if (!dwmOverlays::supported(disk, sha)) {
            puts("SKIP: The installed dwmcore.dll does not have a verified overlay profile.");
            return 0;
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
        const Module module{reinterpret_cast<ULONG_PTR>(view.ptr), 0x484000};
        const HANDLE process = GetCurrentProcess();
        const auto plan = dwmShaders::locate(disk, sha);

        expect(stateOf(process, module, sha, plan) == Mode::Srgb, L"Initial shader state");
        expect(dwmOverlays::inspect(process, module, sha) == dwmOverlays::State::Native,
               L"Initial overlay state");

        auto rejected = plan;
        rejected.regions.front().hash[index(Mode::Gamma22)][0] ^= 1;
        bool rolledBack = false;
        try {
            patch(process, module, sha, rejected, Mode::Gamma22, true);
        } catch (const Failure& error) {
            rolledBack = std::wcscmp(error.operation, L"Patched shader library verification") == 0;
        }
        expect(rolledBack, L"Induced verification failure");
        expect(stateOf(process, module, sha, plan) == Mode::Srgb, L"Shader rollback");
        expect(dwmOverlays::inspect(process, module, sha) == dwmOverlays::State::Native,
               L"Overlay rollback");

        patch(process, module, sha, plan, Mode::Gamma22, true);
        expect(stateOf(process, module, sha, plan) == Mode::Gamma22, L"Committed shader state");
        expect(dwmOverlays::inspect(process, module, sha) == dwmOverlays::State::Composited,
               L"Committed overlay state");
        for (const auto& edit : dwmOverlays::edits) {
            MEMORY_BASIC_INFORMATION page{};
            expect(VirtualQueryEx(process, reinterpret_cast<void*>(module.address + edit.offset),
                                  &page, sizeof(page)) != 0 && page.Protect == PAGE_EXECUTE_READ,
                   L"Overlay code protection restored");
        }
        expect(sha(patcher.readDwmCore()) == dwmOverlays::diskHash, L"Fixture file unchanged");
        puts("Overlay image checks passed: combined patch, rollback and protection restore.");
        return 0;
    } catch (const Failure& error) {
        fwprintf(stderr, L"%ls: 0x%08lx\n", error.operation, error.code);
    } catch (...) {
        fputs("Unexpected overlay image test failure.\n", stderr);
    }
    return 1;
}
