// Process-exit regression probe: a host that exits without destroying its
// OpenXR instance must still end with its own exit code.
//
// xr-sim keeps two threads behind global std::thread objects: the control
// poller, started by xrCreateInstance, and the capture encoder, started by a
// D3D11 xrCreateSession. Only xrDestroyInstance and session teardown join them.
// At ExitProcess Windows terminates both threads and then runs the DLL's static
// destructors, and a std::thread that is still joinable there calls
// std::terminate. Every such host ended 0xC0000409 (abort, then __fastfail),
// with no WER report and no dump, whatever exit code it had asked for.
//
// Each case is a separate process with its own XRSIM_DIR; CTest checks the
// process exit code.
//
//   leak-instance   a headless instance, so the control thread is running;
//                   main then returns 0 without xrDestroyInstance or FreeLibrary
//   leak-session    a D3D11 instance and session, so the encode thread is
//                   running too; main returns 0 without destroying either
//   destroy-unload  create, destroy and FreeLibrary twice, as the OpenXR loader
//                   does around each instance: the DLL must really unload (a
//                   DLL_PROCESS_DETACH with lpReserved == NULL) and load again
//
// The leak cases first require xrsim.log to show that the threads they leak
// were started, so a setup that never started one cannot pass by accident.
// Exit 77 is a skip: no D3D11 device, hardware or WARP.

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11

#include <windows.h>
#include <d3d11.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>

namespace {

constexpr int kSkip = 77;

int fail(const char* what, XrResult xr = XR_SUCCESS) {
    // stderr is unbuffered, so the diagnosis survives however the process ends.
    if (xr == XR_SUCCESS) std::fprintf(stderr, "FAIL: %s\n", what);
    else std::fprintf(stderr, "FAIL: %s (XrResult %d)\n", what, static_cast<int>(xr));
    return 1;
}

std::wstring g_dir;

std::wstring log_path() { return g_dir + L"\\xrsim.log"; }

// The runtime keeps xrsim.log open with read sharing and flushes every line.
std::string read_log() {
    HANDLE file = CreateFileW(log_path().c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    std::string text;
    char chunk[4096];
    DWORD got = 0;
    while (ReadFile(file, chunk, sizeof(chunk), &got, nullptr) && got > 0) text.append(chunk, got);
    CloseHandle(file);
    return text;
}

// Every line waited for here is logged before the call that causes it returns;
// the retry only absorbs another process briefly holding the file.
bool wait_log(const char* needle) {
    for (int waited = 0; waited <= 1000; waited += 10) {
        if (read_log().find(needle) != std::string::npos) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

struct Runtime {
    HMODULE module = nullptr;
    PFN_xrGetInstanceProcAddr gipa = nullptr;
    XrInstance instance = XR_NULL_HANDLE;

    template <typename T>
    T get(const char* name) const {
        PFN_xrVoidFunction fn = nullptr;
        if (!gipa || XR_FAILED(gipa(instance, name, &fn))) return nullptr;
        return reinterpret_cast<T>(fn);
    }
};

// LoadLibrary and negotiate, as the OpenXR loader does. The runtime reads
// XRSIM_DIR and starts a fresh xrsim.log here.
bool load_runtime(const char* path, Runtime* rt) {
    rt->module = LoadLibraryA(path);
    if (!rt->module) return false;
    const auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
        GetProcAddress(rt->module, "xrNegotiateLoaderRuntimeInterface"));
    if (!negotiate) return false;
    XrNegotiateLoaderInfo loader{};
    loader.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
    loader.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
    loader.structSize = sizeof(loader);
    loader.minInterfaceVersion = 1;
    loader.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    loader.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
    loader.maxApiVersion = XR_CURRENT_API_VERSION;
    XrNegotiateRuntimeRequest request{};
    request.structType = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
    request.structVersion = XR_RUNTIME_INFO_STRUCT_VERSION;
    request.structSize = sizeof(request);
    if (XR_FAILED(negotiate(&loader, &request)) || !request.getInstanceProcAddr) return false;
    rt->gipa = request.getInstanceProcAddr;
    return true;
}

XrResult create_instance(Runtime& rt, const char* extension) {
    const auto create = rt.get<PFN_xrCreateInstance>("xrCreateInstance");
    if (!create) return XR_ERROR_FUNCTION_UNSUPPORTED;
    XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(info.applicationInfo.applicationName, "xrsim_exit_probe");
    strcpy_s(info.applicationInfo.engineName, "direct-runtime-test");
    info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    info.enabledExtensionCount = 1;
    info.enabledExtensionNames = &extension;
    return create(&info, &rt.instance);
}

// Hardware when there is one, WARP otherwise: the encode thread starts on either.
ID3D11Device* make_d3d11_device() {
    ID3D11Device* device = nullptr;
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                    D3D11_SDK_VERSION, &device, nullptr, nullptr)))
        return device;
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                    D3D11_SDK_VERSION, &device, nullptr, nullptr)))
        return device;
    return nullptr;
}

// A D3D11 session is what starts the capture encode thread (compositor_init).
XrResult create_d3d11_session(const Runtime& rt, ID3D11Device* device, XrSession* session) {
    const auto getSystem = rt.get<PFN_xrGetSystem>("xrGetSystem");
    const auto requirements =
        rt.get<PFN_xrGetD3D11GraphicsRequirementsKHR>("xrGetD3D11GraphicsRequirementsKHR");
    const auto createSession = rt.get<PFN_xrCreateSession>("xrCreateSession");
    if (!getSystem || !requirements || !createSession) return XR_ERROR_FUNCTION_UNSUPPORTED;
    XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrResult xr = getSystem(rt.instance, &systemInfo, &system);
    if (XR_FAILED(xr)) return xr;
    XrGraphicsRequirementsD3D11KHR graphics{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    xr = requirements(rt.instance, system, &graphics);
    if (XR_FAILED(xr)) return xr;
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = device;
    XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO};
    info.next = &binding;
    info.systemId = system;
    return createSession(rt.instance, &info, session);
}

// Start what a careless host leaks, then return from main with it all live.
int leak(const char* dll, bool withSession) {
    ID3D11Device* device = nullptr;
    if (withSession) {
        device = make_d3d11_device();
        if (!device) {
            std::fprintf(stderr, "SKIP: no D3D11 device, hardware or WARP\n");
            return kSkip;
        }
    }
    Runtime rt;
    if (!load_runtime(dll, &rt)) return fail("load and negotiate the runtime");
    XrResult xr = create_instance(rt, withSession ? XR_KHR_D3D11_ENABLE_EXTENSION_NAME
                                                  : XR_MND_HEADLESS_EXTENSION_NAME);
    if (XR_FAILED(xr)) return fail("xrCreateInstance", xr);
    if (!wait_log("control channel live")) return fail("the control thread did not start");
    if (withSession) {
        XrSession session = XR_NULL_HANDLE;
        xr = create_d3d11_session(rt, device, &session);
        if (XR_FAILED(xr)) return fail("xrCreateSession", xr);
        if (!wait_log("compositor ready")) return fail("the encode thread did not start");
    }
    // Nothing is destroyed, released or unloaded. The process exit code CTest
    // sees must be this return value.
    std::printf("returning 0 with a live instance%s; the process must exit 0\n",
                withSession ? " and D3D11 session" : "");
    std::fflush(stdout);
    return 0;
}

int destroy_unload(const char* dll) {
    ID3D11Device* device = make_d3d11_device();
    if (!device) {
        std::fprintf(stderr, "SKIP: no D3D11 device, hardware or WARP\n");
        return kSkip;
    }
    const std::wstring base = g_dir;
    for (int cycle = 1; cycle <= 2; ++cycle) {
        // Each load reads XRSIM_DIR again and starts its own log. A directory per
        // cycle keeps one cycle's checks from passing on the previous one's lines.
        g_dir = base + L"\\cycle" + std::to_wstring(cycle);
        CreateDirectoryW(g_dir.c_str(), nullptr);
        DeleteFileW(log_path().c_str());
        if (!SetEnvironmentVariableW(L"XRSIM_DIR", g_dir.c_str())) return fail("set XRSIM_DIR");

        Runtime rt;
        if (!load_runtime(dll, &rt)) return fail("load and negotiate the runtime");
        XrResult xr = create_instance(rt, XR_KHR_D3D11_ENABLE_EXTENSION_NAME);
        if (XR_FAILED(xr)) return fail("xrCreateInstance", xr);
        XrSession session = XR_NULL_HANDLE;
        xr = create_d3d11_session(rt, device, &session);
        if (XR_FAILED(xr)) return fail("xrCreateSession", xr);
        if (!wait_log("control channel live")) return fail("the control thread did not start");
        if (!wait_log("compositor ready")) return fail("the encode thread did not start");

        const auto destroySession = rt.get<PFN_xrDestroySession>("xrDestroySession");
        const auto destroyInstance = rt.get<PFN_xrDestroyInstance>("xrDestroyInstance");
        if (!destroySession || !destroyInstance) return fail("resolve the destroy calls");
        xr = destroySession(session);
        if (XR_FAILED(xr)) return fail("xrDestroySession", xr);
        xr = destroyInstance(rt.instance);
        if (XR_FAILED(xr)) return fail("xrDestroyInstance", xr);
        if (!wait_log("session torn down")) return fail("session teardown was not logged");
        if (!wait_log("instance destroyed")) return fail("instance teardown was not logged");

        // Unload as the loader does after xrDestroyInstance, then prove the module
        // left the process, which means its detach ran with lpReserved == NULL.
        wchar_t path[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW(rt.module, path, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return fail("GetModuleFileName");
        if (GetModuleHandleW(path) != rt.module) return fail("the loaded runtime is not found by path");
        if (!FreeLibrary(rt.module)) return fail("FreeLibrary");
        if (GetModuleHandleW(path)) return fail("FreeLibrary left the runtime loaded");
    }
    device->Release();
    std::printf("PASS: create, destroy and FreeLibrary twice; the runtime unloaded and reloaded\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr,
                     "usage: xrsim_exit_probe <xrsim.dll> <leak-instance|leak-session|destroy-unload>\n");
        return 2;
    }
    wchar_t dir[32768] = {};
    const DWORD n = GetEnvironmentVariableW(L"XRSIM_DIR", dir, static_cast<DWORD>(std::size(dir)));
    if (n == 0 || n >= std::size(dir)) return fail("XRSIM_DIR is missing");
    g_dir = dir;
    // The runtime rotates the log at load; deleting it too means a log that
    // failed to open cannot show a previous run's lines.
    DeleteFileW(log_path().c_str());

    const std::string mode = argv[2];
    if (mode == "leak-instance") return leak(argv[1], false);
    if (mode == "leak-session") return leak(argv[1], true);
    if (mode == "destroy-unload") return destroy_unload(argv[1]);
    return fail("unknown case");
}
