#ifndef NOMINMAX
#define NOMINMAX
#endif
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_OPENGL
#define XR_USE_GRAPHICS_API_VULKAN

#include <windows.h>
#include <d3d9.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <gl/GL.h>
#include <vulkan/vulkan.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <xrsim/xrsim_extensions.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <future>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Api {
    HMODULE runtime = nullptr;
    HMODULE layer = nullptr;
    PFN_xrGetInstanceProcAddr gipa = nullptr;
    XrInstance instance = XR_NULL_HANDLE;

    template <typename T>
    T get(const char* name) const {
        PFN_xrVoidFunction fn = nullptr;
        if (!gipa || XR_FAILED(gipa(instance, name, &fn))) return nullptr;
        return reinterpret_cast<T>(fn);
    }
};

PFN_xrCreateInstance runtimeCreateInstance;
XrResult XRAPI_CALL create_under_layer(const XrInstanceCreateInfo* info,
                                      const XrApiLayerCreateInfo*, XrInstance* instance) {
    return runtimeCreateInstance(info, instance);
}

struct Graphics {
    std::string name;
    const char* extension = nullptr;
    const void* binding = nullptr;
    XrStructureType imageType = XR_TYPE_UNKNOWN;
    bool softwareAdapter = false;
    IDirect3D9* d3d9 = nullptr;
    IDirect3DDevice9* d3d9Device = nullptr;
    ID3D10Device1* d3d10 = nullptr;
    ID3D11Device* d3d11 = nullptr;
    ID3D12Device* d3d12 = nullptr;
    ID3D12CommandQueue* d3d12Queue = nullptr;
    IDXGIFactory4* dxgiFactory = nullptr;
    HWND window = nullptr;
    HDC glDC = nullptr;
    HGLRC glRC = nullptr;
    HMODULE vkModule = nullptr;
    VkInstance vkInstance = VK_NULL_HANDLE;
    VkDevice vkDevice = VK_NULL_HANDLE;
    PFN_vkDestroyInstance vkDestroyInstance = nullptr;
    PFN_vkDestroyDevice vkDestroyDevice = nullptr;

    XrGraphicsBindingD3D9XRSIM b9{XR_TYPE_GRAPHICS_BINDING_D3D9_XRSIM};
    XrGraphicsBindingD3D10XRSIM b10{XR_TYPE_GRAPHICS_BINDING_D3D10_XRSIM};
    XrGraphicsBindingD3D11KHR b11{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    XrGraphicsBindingD3D12KHR b12{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    XrGraphicsBindingOpenGLWin32KHR bgl{XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR};
    XrGraphicsBindingVulkanKHR bvk{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};

    ~Graphics() {
        if (glRC) { wglMakeCurrent(nullptr, nullptr); wglDeleteContext(glRC); }
        if (glDC && window) ReleaseDC(window, glDC);
        if (window) DestroyWindow(window);
        if (vkDevice && vkDestroyDevice) vkDestroyDevice(vkDevice, nullptr);
        if (vkInstance && vkDestroyInstance) vkDestroyInstance(vkInstance, nullptr);
        if (vkModule) FreeLibrary(vkModule);
        if (d3d12Queue) d3d12Queue->Release();
        if (d3d12) d3d12->Release();
        if (dxgiFactory) dxgiFactory->Release();
        if (d3d11) d3d11->Release();
        if (d3d10) d3d10->Release();
        if (d3d9Device) d3d9Device->Release();
        if (d3d9) d3d9->Release();
    }
};

bool make_window(Graphics& g) {
    static const wchar_t* cls = L"XrSimProbeWindow";
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = cls;
    RegisterClassW(&wc);
    g.window = CreateWindowW(cls, L"xr-sim probe", WS_OVERLAPPEDWINDOW,
                             0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    return g.window != nullptr;
}

bool init_d3d9(Graphics& g) {
    if (!make_window(g)) {
        std::fprintf(stderr, "D3D9 probe: CreateWindow failed (%lu)\n", GetLastError());
        return false;
    }
    g.d3d9 = Direct3DCreate9(D3D_SDK_VERSION);
    if (!g.d3d9) {
        std::fprintf(stderr, "D3D9 probe: Direct3DCreate9 returned null\n");
        return false;
    }
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = g.window;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = 64;
    pp.BackBufferHeight = 64;
    pp.BackBufferCount = 1;
    const HRESULT h0 = g.d3d9->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g.window,
        D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &pp, &g.d3d9Device);
    HRESULT h1 = S_OK, h2 = S_OK, h3 = S_OK;
    if (FAILED(h0)) h1 = g.d3d9->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g.window,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &pp, &g.d3d9Device);
    if (FAILED(h0) && FAILED(h1)) h2 = g.d3d9->CreateDevice(
        D3DADAPTER_DEFAULT, D3DDEVTYPE_REF, g.window,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &pp, &g.d3d9Device);
    if (FAILED(h0) && FAILED(h1) && FAILED(h2)) h3 = g.d3d9->CreateDevice(
        D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, g.window,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &pp, &g.d3d9Device);
    if (!g.d3d9Device) {
        std::fprintf(stderr, "D3D9 probe: CreateDevice HRESULTs %08lx %08lx %08lx %08lx\n",
                     static_cast<unsigned long>(h0), static_cast<unsigned long>(h1),
                     static_cast<unsigned long>(h2), static_cast<unsigned long>(h3));
        return false;
    }
    g.extension = XR_XRSIM_D3D9_ENABLE_EXTENSION_NAME;
    g.b9.device = g.d3d9Device;
    g.binding = &g.b9;
    g.imageType = XR_TYPE_SWAPCHAIN_IMAGE_D3D9_XRSIM;
    return true;
}

bool init_d3d10(Graphics& g) {
    if (FAILED(D3D10CreateDevice1(nullptr, D3D10_DRIVER_TYPE_HARDWARE, nullptr, 0,
            D3D10_FEATURE_LEVEL_10_0, D3D10_1_SDK_VERSION, &g.d3d10))) {
        g.softwareAdapter = true;
        if (FAILED(D3D10CreateDevice1(nullptr, D3D10_DRIVER_TYPE_WARP, nullptr, 0,
                D3D10_FEATURE_LEVEL_10_0, D3D10_1_SDK_VERSION, &g.d3d10))) return false;
    }
    g.extension = XR_XRSIM_D3D10_ENABLE_EXTENSION_NAME;
    g.b10.device = g.d3d10;
    g.binding = &g.b10;
    g.imageType = XR_TYPE_SWAPCHAIN_IMAGE_D3D10_XRSIM;
    return true;
}

bool init_d3d11(Graphics& g) {
    D3D_FEATURE_LEVEL level{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &g.d3d11, &level, nullptr))) {
        g.softwareAdapter = true;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                D3D11_SDK_VERSION, &g.d3d11, &level, nullptr))) return false;
    }
    g.extension = XR_KHR_D3D11_ENABLE_EXTENSION_NAME;
    g.b11.device = g.d3d11;
    g.binding = &g.b11;
    g.imageType = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR;
    return true;
}

bool init_d3d12(Graphics& g) {
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&g.dxgiFactory)))) return false;
    IDXGIAdapter1* adapter = nullptr;
    SIZE_T bestMemory = 0;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* candidate = nullptr;
        if (g.dxgiFactory->EnumAdapters1(i, &candidate) != S_OK) break;
        DXGI_ADAPTER_DESC1 desc{};
        candidate->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            (!adapter || desc.DedicatedVideoMemory > bestMemory)) {
            if (adapter) adapter->Release();
            adapter = candidate;
            bestMemory = desc.DedicatedVideoMemory;
        } else {
            candidate->Release();
        }
    }
    if (!adapter) {
        g.softwareAdapter = true;
        g.dxgiFactory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
    }
    HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.d3d12));
    if (adapter) adapter->Release();
    if (FAILED(hr)) return false;
    D3D12_COMMAND_QUEUE_DESC q{};
    q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g.d3d12->CreateCommandQueue(&q, IID_PPV_ARGS(&g.d3d12Queue)))) return false;
    g.extension = XR_KHR_D3D12_ENABLE_EXTENSION_NAME;
    g.b12.device = g.d3d12;
    g.b12.queue = g.d3d12Queue;
    g.binding = &g.b12;
    g.imageType = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
    return true;
}

bool init_opengl(Graphics& g) {
    if (!make_window(g)) return false;
    g.glDC = GetDC(g.window);
    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    const int pf = ChoosePixelFormat(g.glDC, &pfd);
    if (!pf || !SetPixelFormat(g.glDC, pf, &pfd)) return false;
    g.glRC = wglCreateContext(g.glDC);
    if (!g.glRC || !wglMakeCurrent(g.glDC, g.glRC)) return false;
    g.extension = XR_KHR_OPENGL_ENABLE_EXTENSION_NAME;
    g.bgl.hDC = g.glDC;
    g.bgl.hGLRC = g.glRC;
    g.binding = &g.bgl;
    g.imageType = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;
    return true;
}

bool init_vulkan(Graphics& g) {
    g.vkModule = LoadLibraryW(L"vulkan-1.dll");
    if (!g.vkModule) return false;
    const auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(g.vkModule, "vkGetInstanceProcAddr"));
    if (!gipa) return false;
    const auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!createInstance) return false;
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "xrsim_probe";
    ai.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    if (createInstance(&ici, nullptr, &g.vkInstance) != VK_SUCCESS) return false;
    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        gipa(g.vkInstance, "vkEnumeratePhysicalDevices"));
    const auto getQueues = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        gipa(g.vkInstance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    const auto createDevice = reinterpret_cast<PFN_vkCreateDevice>(gipa(g.vkInstance, "vkCreateDevice"));
    g.vkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(g.vkInstance, "vkDestroyInstance"));
    if (!enumerate || !getQueues || !createDevice) return false;
    uint32_t count = 0;
    if (enumerate(g.vkInstance, &count, nullptr) != VK_SUCCESS || count == 0) return false;
    std::vector<VkPhysicalDevice> physical(count);
    if (enumerate(g.vkInstance, &count, physical.data()) != VK_SUCCESS) return false;
    uint32_t qCount = 0;
    getQueues(physical[0], &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> queues(qCount);
    getQueues(physical[0], &qCount, queues.data());
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < qCount; ++i)
        if (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family = i; break; }
    if (family == UINT32_MAX) return false;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    if (createDevice(physical[0], &dci, nullptr, &g.vkDevice) != VK_SUCCESS) return false;
    const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(g.vkInstance, "vkGetDeviceProcAddr"));
    g.vkDestroyDevice = gdpa ? reinterpret_cast<PFN_vkDestroyDevice>(gdpa(g.vkDevice, "vkDestroyDevice")) : nullptr;
    g.extension = XR_KHR_VULKAN_ENABLE_EXTENSION_NAME;
    g.bvk.instance = g.vkInstance;
    g.bvk.physicalDevice = physical[0];
    g.bvk.device = g.vkDevice;
    g.bvk.queueFamilyIndex = family;
    g.bvk.queueIndex = 0;
    g.binding = &g.bvk;
    g.imageType = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
    return true;
}

bool init_graphics(Graphics& g, const std::string& name) {
    g.name = name;
    if (name == "headless") { g.extension = XR_MND_HEADLESS_EXTENSION_NAME; return true; }
    if (name == "d3d9") return init_d3d9(g);
    if (name == "d3d10") return init_d3d10(g);
    if (name == "d3d11") return init_d3d11(g);
    if (name == "d3d12") return init_d3d12(g);
    if (name == "opengl") return init_opengl(g);
    if (name == "vulkan") return init_vulkan(g);
    return false;
}

bool enumerate_images(const Api& api, XrSwapchain swapchain, const Graphics& g, uint32_t count) {
    const auto enumerate = api.get<PFN_xrEnumerateSwapchainImages>("xrEnumerateSwapchainImages");
    if (!enumerate) return false;
    XrResult result = XR_ERROR_RUNTIME_FAILURE;
    if (g.name == "d3d9") {
        std::vector<XrSwapchainImageD3D9XRSIM> v(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D9_XRSIM});
        result = enumerate(swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(v.data()));
    } else if (g.name == "d3d10") {
        std::vector<XrSwapchainImageD3D10XRSIM> v(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D10_XRSIM});
        result = enumerate(swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(v.data()));
    } else if (g.name == "d3d11") {
        std::vector<XrSwapchainImageD3D11KHR> v(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        result = enumerate(swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(v.data()));
    } else if (g.name == "d3d12") {
        std::vector<XrSwapchainImageD3D12KHR> v(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        result = enumerate(swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(v.data()));
    } else if (g.name == "opengl") {
        std::vector<XrSwapchainImageOpenGLKHR> v(count, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR});
        result = enumerate(swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(v.data()));
    } else if (g.name == "vulkan") {
        std::vector<XrSwapchainImageVulkanKHR> v(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        result = enumerate(swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(v.data()));
    }
    return XR_SUCCEEDED(result);
}

bool same_luid(const LUID& left, const LUID& right) {
    return left.LowPart == right.LowPart && left.HighPart == right.HighPart;
}

bool dxgi_device_luid(IUnknown* device, LUID* luid) {
    if (!device || !luid) return false;
    IDXGIDevice* dxgiDevice = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) return false;
    IDXGIAdapter* adapter = nullptr;
    const HRESULT getAdapter = dxgiDevice->GetAdapter(&adapter);
    dxgiDevice->Release();
    if (FAILED(getAdapter) || !adapter) return false;
    DXGI_ADAPTER_DESC desc{};
    const HRESULT getDesc = adapter->GetDesc(&desc);
    adapter->Release();
    if (FAILED(getDesc)) return false;
    *luid = desc.AdapterLuid;
    return true;
}

XrResult validate_required_luid(const char* backend, const LUID& required,
                                const LUID& actual) {
    if (same_luid(required, actual)) return XR_SUCCESS;
    std::fprintf(stderr,
        "FAIL: %s runtime adapter LUID %08lx:%08lx does not match device %08lx:%08lx\n",
        backend,
        static_cast<unsigned long>(required.HighPart),
        static_cast<unsigned long>(required.LowPart),
        static_cast<unsigned long>(actual.HighPart),
        static_cast<unsigned long>(actual.LowPart));
    return XR_ERROR_GRAPHICS_DEVICE_INVALID;
}

XrResult call_graphics_requirements(const Api& api, const Graphics& g, XrSystemId system) {
    if (g.name == "headless") return XR_SUCCESS;
    if (g.name == "d3d9") {
        XrGraphicsRequirementsD3D9XRSIM r{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D9_XRSIM};
        const auto fn = api.get<PFN_xrGetD3D9GraphicsRequirementsXRSIM>(
            "xrGetD3D9GraphicsRequirementsXRSIM");
        return fn ? fn(api.instance, system, &r) : XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    if (g.name == "d3d10") {
        XrGraphicsRequirementsD3D10XRSIM r{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D10_XRSIM};
        const auto fn = api.get<PFN_xrGetD3D10GraphicsRequirementsXRSIM>(
            "xrGetD3D10GraphicsRequirementsXRSIM");
        const XrResult result = fn ? fn(api.instance, system, &r) : XR_ERROR_FUNCTION_UNSUPPORTED;
        if (XR_FAILED(result) || g.softwareAdapter) return result;
        LUID actual{};
        if (!dxgi_device_luid(g.d3d10, &actual)) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
        return validate_required_luid("D3D10", r.adapterLuid, actual);
    }
    if (g.name == "d3d11") {
        XrGraphicsRequirementsD3D11KHR r{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
        const auto fn = api.get<PFN_xrGetD3D11GraphicsRequirementsKHR>(
            "xrGetD3D11GraphicsRequirementsKHR");
        const XrResult result = fn ? fn(api.instance, system, &r) : XR_ERROR_FUNCTION_UNSUPPORTED;
        if (XR_FAILED(result) || g.softwareAdapter) return result;
        LUID actual{};
        if (!dxgi_device_luid(g.d3d11, &actual)) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
        return validate_required_luid("D3D11", r.adapterLuid, actual);
    }
    if (g.name == "d3d12") {
        XrGraphicsRequirementsD3D12KHR r{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
        const auto fn = api.get<PFN_xrGetD3D12GraphicsRequirementsKHR>(
            "xrGetD3D12GraphicsRequirementsKHR");
        const XrResult result = fn ? fn(api.instance, system, &r) : XR_ERROR_FUNCTION_UNSUPPORTED;
        if (XR_FAILED(result) || g.softwareAdapter) return result;
        return validate_required_luid("D3D12", r.adapterLuid, g.d3d12->GetAdapterLuid());
    }
    if (g.name == "opengl") {
        XrGraphicsRequirementsOpenGLKHR r{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR};
        const auto fn = api.get<PFN_xrGetOpenGLGraphicsRequirementsKHR>(
            "xrGetOpenGLGraphicsRequirementsKHR");
        return fn ? fn(api.instance, system, &r) : XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    if (g.name == "vulkan") {
        XrGraphicsRequirementsVulkanKHR r{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
        const auto fn = api.get<PFN_xrGetVulkanGraphicsRequirementsKHR>(
            "xrGetVulkanGraphicsRequirementsKHR");
        return fn ? fn(api.instance, system, &r) : XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

int fail(const char* message, XrResult result = XR_SUCCESS) {
    if (result == XR_SUCCESS) std::fprintf(stderr, "FAIL: %s\n", message);
    else std::fprintf(stderr, "FAIL: %s (XrResult %d)\n", message, result);
    return 1;
}

std::wstring control_dir() {
    wchar_t value[32768]{};
    DWORD n = GetEnvironmentVariableW(L"XRSIM_DIR", value,
                                      static_cast<DWORD>(sizeof(value) / sizeof(value[0])));
    if (n > 0 && n < sizeof(value) / sizeof(value[0])) return value;
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", value,
                                static_cast<DWORD>(sizeof(value) / sizeof(value[0])));
    if (n == 0 || n >= sizeof(value) / sizeof(value[0])) return L"";
    return std::wstring(value) + L"\\xr-sim";
}

bool read_command_sequence(const std::wstring& dir, uint64_t* sequence) {
    const std::wstring path = dir + L"\\state.json";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    char text[16384]{};
    DWORD read = 0;
    const BOOL ok = ReadFile(file, text, sizeof(text) - 1, &read, nullptr);
    CloseHandle(file);
    if (!ok) return false;
    text[read] = '\0';
    const char* key = std::strstr(text, "\"cmdSeq\"");
    const char* colon = key ? std::strchr(key, ':') : nullptr;
    if (!colon) return false;
    *sequence = _strtoui64(colon + 1, nullptr, 10);
    return true;
}

bool send_control_command(const char* command) {
    const std::wstring dir = control_dir();
    if (dir.empty()) return false;

    uint64_t before = 0;
    bool haveState = false;
    for (int i = 0; i < 200 && !haveState; ++i) {
        haveState = read_command_sequence(dir, &before);
        if (!haveState) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!haveState) return false;

    const std::wstring path = dir + L"\\command.txt";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const std::string line = std::string(command) + "\n";
    DWORD written = 0;
    const BOOL wrote = WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    CloseHandle(file);
    if (!wrote || written != line.size()) return false;

    for (int i = 0; i < 300; ++i) {
        uint64_t after = 0;
        if (read_command_sequence(dir, &after) && after >= before + 1) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

XrResult advance_empty_frame(const Api& api, XrSession session) {
    XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState frameState{XR_TYPE_FRAME_STATE};
    XrResult xr = api.get<PFN_xrWaitFrame>("xrWaitFrame")(session, &waitInfo, &frameState);
    if (XR_FAILED(xr)) return xr;
    XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
    xr = api.get<PFN_xrBeginFrame>("xrBeginFrame")(session, &beginInfo);
    if (XR_FAILED(xr)) return xr;
    XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
    endInfo.displayTime = frameState.predictedDisplayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    return api.get<PFN_xrEndFrame>("xrEndFrame")(session, &endInfo);
}

bool check_frame_pacing(const Api& api, XrSession session) {
    using namespace std::chrono_literals;
    const auto wait = api.get<PFN_xrWaitFrame>("xrWaitFrame");
    const auto begin = api.get<PFN_xrBeginFrame>("xrBeginFrame");
    const auto end = api.get<PFN_xrEndFrame>("xrEndFrame");
    const auto end_at = [&](XrTime time) {
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.displayTime = time;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        return end(session, &info);
    };
    if (begin(session, nullptr) != XR_ERROR_CALL_ORDER_INVALID ||
        end_at(1) != XR_ERROR_CALL_ORDER_INVALID) return false;
    XrFrameState first{XR_TYPE_FRAME_STATE}, second{XR_TYPE_FRAME_STATE};
    if (wait(session, nullptr, &first) != XR_SUCCESS) return false;
    auto next = std::async(std::launch::async, [&] { return wait(session, nullptr, &second); });
    const bool blocked = next.wait_for(100ms) == std::future_status::timeout;
    if (begin(session, nullptr) != XR_SUCCESS) return false;
    if (next.wait_for(750ms) != std::future_status::ready || next.get() != XR_SUCCESS || !blocked)
        return false;
    if (second.predictedDisplayTime <= first.predictedDisplayTime ||
        begin(session, nullptr) != XR_FRAME_DISCARDED ||
        begin(session, nullptr) != XR_ERROR_CALL_ORDER_INVALID ||
        end_at(second.predictedDisplayTime) != XR_SUCCESS) return false;

    if (!send_control_command("pace timeout 4000\npace onstarve hold\npace step")) return false;
    auto step = std::async(std::launch::async, [&] { return wait(session, nullptr, &second); });
    const bool parked = step.wait_for(100ms) == std::future_status::timeout;
    if (!send_control_command("step off")) return false;
    if (step.wait_for(750ms) != std::future_status::ready || step.get() != XR_SUCCESS || !parked)
        return false;
    return begin(session, nullptr) == XR_SUCCESS && end_at(second.predictedDisplayTime) == XR_SUCCESS &&
           send_control_command("pace timeout 30000\npace onstarve advance");
}

} // namespace

int main(int argc, char** argv) {
    const bool captureProbe = argc == 5 && std::strcmp(argv[2], "d3d11") == 0 &&
                              (std::strcmp(argv[4], "mono") == 0 || std::strcmp(argv[4], "distinct") == 0);
    if (argc != 3 && !captureProbe) {
        std::fprintf(stderr, "usage: xrsim_probe <xrsim.dll> <backend> [<xrtape_layer.dll> <mono|distinct> (D3D11 only)]\n");
        return 2;
    }

    Graphics graphics;
    if (!init_graphics(graphics, argv[2])) {
        std::fprintf(stderr, "SKIP: graphics backend '%s' is unavailable on this machine\n", argv[2]);
        return 77;
    }

    Api api;
    api.runtime = LoadLibraryA(argv[1]);
    if (!api.runtime) return fail("LoadLibrary failed");
    const auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
        GetProcAddress(api.runtime, "xrNegotiateLoaderRuntimeInterface"));
    if (!negotiate) return fail("negotiate export missing");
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
    XrResult xr = negotiate(&loader, &request);
    if (XR_FAILED(xr) || !request.getInstanceProcAddr) return fail("runtime negotiation", xr);
    api.gipa = request.getInstanceProcAddr;

    PFN_xrVoidFunction createRaw = nullptr;
    xr = api.gipa(XR_NULL_HANDLE, "xrCreateInstance", &createRaw);
    if (XR_FAILED(xr) || !createRaw) return fail("resolve xrCreateInstance", xr);
    const auto createInstance = reinterpret_cast<PFN_xrCreateInstance>(createRaw);
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ici.applicationInfo.applicationName, "xrsim_probe");
    strcpy_s(ici.applicationInfo.engineName, "direct-runtime-test");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    const char* extensions[] = {graphics.extension, XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME};
    ici.enabledExtensionCount = graphics.name == "d3d11" ? 2 : 1;
    ici.enabledExtensionNames = extensions;
    if (captureProbe) {
        api.layer = LoadLibraryA(argv[3]);
        if (!api.layer) return fail("LoadLibrary xr-tape");
        const auto negotiateLayer = reinterpret_cast<PFN_xrNegotiateLoaderApiLayerInterface>(
            GetProcAddress(api.layer, "xrNegotiateLoaderApiLayerInterface"));
        if (!negotiateLayer) return fail("resolve xr-tape negotiation");
        XrNegotiateApiLayerRequest layerRequest{};
        layerRequest.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST;
        layerRequest.structVersion = XR_API_LAYER_INFO_STRUCT_VERSION;
        layerRequest.structSize = sizeof(layerRequest);
        const char* layerName = "XR_APILAYER_XRTAPE_recorder";
        xr = negotiateLayer(&loader, layerName, &layerRequest);
        if (XR_FAILED(xr) || !layerRequest.createApiLayerInstance || !layerRequest.getInstanceProcAddr)
            return fail("xr-tape negotiation", xr);
        runtimeCreateInstance = createInstance;
        XrApiLayerNextInfo next{};
        next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        next.structSize = sizeof(next);
        strcpy_s(next.layerName, layerName);
        next.nextGetInstanceProcAddr = api.gipa;
        next.nextCreateApiLayerInstance = create_under_layer;
        XrApiLayerCreateInfo layerInfo{};
        layerInfo.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
        layerInfo.structVersion = XR_API_LAYER_CREATE_INFO_STRUCT_VERSION;
        layerInfo.structSize = sizeof(layerInfo);
        layerInfo.nextInfo = &next;
        xr = layerRequest.createApiLayerInstance(&ici, &layerInfo, &api.instance);
        api.gipa = layerRequest.getInstanceProcAddr;
    } else {
        xr = createInstance(&ici, &api.instance);
    }
    if (XR_FAILED(xr)) return fail("xrCreateInstance", xr);

    const auto getSystem = api.get<PFN_xrGetSystem>("xrGetSystem");
    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    xr = getSystem(api.instance, &sgi, &system);
    if (XR_FAILED(xr)) return fail("xrGetSystem", xr);

    const auto stringToPath = api.get<PFN_xrStringToPath>("xrStringToPath");
    XrPath leftHand = XR_NULL_PATH;
    XrPath rightHand = XR_NULL_PATH;
    XrPath userHead = XR_NULL_PATH;
    XrPath menuClick = XR_NULL_PATH;
    XrPath squeezeLeft = XR_NULL_PATH;
    XrPath squeezeRight = XR_NULL_PATH;
    XrPath touchProfile = XR_NULL_PATH;
    xr = stringToPath(api.instance, "/user/hand/left", &leftHand);
    if (XR_FAILED(xr)) return fail("xrStringToPath(left hand)", xr);
    xr = stringToPath(api.instance, "/user/hand/right", &rightHand);
    if (XR_FAILED(xr)) return fail("xrStringToPath(right hand)", xr);
    xr = stringToPath(api.instance, "/user/head", &userHead);
    if (XR_FAILED(xr)) return fail("xrStringToPath(head)", xr);
    xr = stringToPath(api.instance, "/user/hand/left/input/menu/click", &menuClick);
    if (XR_FAILED(xr)) return fail("xrStringToPath(menu)", xr);
    xr = stringToPath(api.instance, "/user/hand/left/input/squeeze/value", &squeezeLeft);
    if (XR_FAILED(xr)) return fail("xrStringToPath(left squeeze)", xr);
    xr = stringToPath(api.instance, "/user/hand/right/input/squeeze/value", &squeezeRight);
    if (XR_FAILED(xr)) return fail("xrStringToPath(right squeeze)", xr);
    xr = stringToPath(api.instance, "/interaction_profiles/oculus/touch_controller", &touchProfile);
    if (XR_FAILED(xr)) return fail("xrStringToPath(touch profile)", xr);

    XrActionSetCreateInfo actionSetInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(actionSetInfo.actionSetName, "xrsim_probe");
    strcpy_s(actionSetInfo.localizedActionSetName, "xr-sim probe");
    XrActionSet actionSet = XR_NULL_HANDLE;
    xr = api.get<PFN_xrCreateActionSet>("xrCreateActionSet")(
        api.instance, &actionSetInfo, &actionSet);
    if (XR_FAILED(xr)) return fail("xrCreateActionSet", xr);

    XrActionCreateInfo actionInfo{XR_TYPE_ACTION_CREATE_INFO};
    actionInfo.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
    strcpy_s(actionInfo.actionName, "menu");
    strcpy_s(actionInfo.localizedActionName, "Menu");
    actionInfo.countSubactionPaths = 1;
    actionInfo.subactionPaths = &leftHand;
    XrAction menuAction = XR_NULL_HANDLE;
    xr = api.get<PFN_xrCreateAction>("xrCreateAction")(actionSet, &actionInfo, &menuAction);
    if (XR_FAILED(xr)) return fail("xrCreateAction", xr);

    // One float action bound to BOTH hands, the shape every two-handed grip uses.
    const XrPath bothHands[2] = {leftHand, rightHand};
    XrActionCreateInfo squeezeInfo{XR_TYPE_ACTION_CREATE_INFO};
    squeezeInfo.actionType = XR_ACTION_TYPE_FLOAT_INPUT;
    strcpy_s(squeezeInfo.actionName, "squeeze");
    strcpy_s(squeezeInfo.localizedActionName, "Squeeze");
    squeezeInfo.countSubactionPaths = 2;
    squeezeInfo.subactionPaths = bothHands;
    XrAction squeezeAction = XR_NULL_HANDLE;
    xr = api.get<PFN_xrCreateAction>("xrCreateAction")(actionSet, &squeezeInfo, &squeezeAction);
    if (XR_FAILED(xr)) return fail("xrCreateAction(squeeze)", xr);

    // All of a profile's bindings in one call, as a real application suggests them.
    const XrActionSuggestedBinding bindings[3] = {
        {menuAction, menuClick},
        {squeezeAction, squeezeLeft},
        {squeezeAction, squeezeRight},
    };
    XrInteractionProfileSuggestedBinding suggested{
        XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggested.interactionProfile = touchProfile;
    suggested.countSuggestedBindings = 3;
    suggested.suggestedBindings = bindings;
    xr = api.get<PFN_xrSuggestInteractionProfileBindings>(
        "xrSuggestInteractionProfileBindings")(api.instance, &suggested);
    if (XR_FAILED(xr)) return fail("xrSuggestInteractionProfileBindings", xr);

    xr = call_graphics_requirements(api, graphics, system);
    if (XR_FAILED(xr)) return fail("graphics requirements", xr);

    const auto createSession = api.get<PFN_xrCreateSession>("xrCreateSession");
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = graphics.binding;
    sci.systemId = system;
    XrSession session = XR_NULL_HANDLE;
    xr = createSession(api.instance, &sci, &session);
    if (XR_FAILED(xr)) return fail("xrCreateSession", xr);

    XrSessionActionSetsAttachInfo attachInfo{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attachInfo.countActionSets = 1;
    attachInfo.actionSets = &actionSet;
    xr = api.get<PFN_xrAttachSessionActionSets>("xrAttachSessionActionSets")(
        session, &attachInfo);
    if (XR_FAILED(xr)) return fail("xrAttachSessionActionSets", xr);

    XrSwapchain eyes[2]{};
    XrSwapchain depth = XR_NULL_HANDLE;
    uint32_t arraySize = 1;
    XrSpace space = XR_NULL_HANDLE;
    if (graphics.name != "headless") {
        const auto enumFormats = api.get<PFN_xrEnumerateSwapchainFormats>("xrEnumerateSwapchainFormats");
        uint32_t formatCount = 0;
        xr = enumFormats(session, 0, &formatCount, nullptr);
        if (XR_FAILED(xr) || formatCount == 0) return fail("enumerate formats", xr);
        std::vector<int64_t> formats(formatCount);
        xr = enumFormats(session, formatCount, &formatCount, formats.data());
        if (XR_FAILED(xr)) return fail("read formats", xr);
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        ci.format = formats[0];
        ci.sampleCount = 1;
        ci.width = 64;
        ci.height = 64;
        ci.faceCount = 1;
        // Exercise the stereo texture-array path used by UE-era catalog clients.
        // D3D9 and legacy OpenGL use one swapchain per eye instead.
        ci.arraySize = (graphics.name == "d3d10" || graphics.name == "d3d11" ||
                        graphics.name == "d3d12" || graphics.name == "vulkan") ? 2u : 1u;
        arraySize = ci.arraySize;
        ci.mipCount = 1;
        for (uint32_t eye = 0; eye < (arraySize == 2 ? 1u : 2u); ++eye) {
            xr = api.get<PFN_xrCreateSwapchain>("xrCreateSwapchain")(session, &ci, &eyes[eye]);
            if (XR_FAILED(xr)) return fail("xrCreateSwapchain", xr);
            uint32_t imageCount = 0;
            xr = api.get<PFN_xrEnumerateSwapchainImages>("xrEnumerateSwapchainImages")(
                eyes[eye], 0, &imageCount, nullptr);
            if (XR_FAILED(xr) || imageCount != 3 || !enumerate_images(api, eyes[eye], graphics, imageCount))
                return fail("enumerate swapchain images", xr);
        }
        if (arraySize == 2) eyes[1] = eyes[0];
        if (graphics.name == "d3d11") {
            ci.format = DXGI_FORMAT_D32_FLOAT;
            ci.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            xr = api.get<PFN_xrCreateSwapchain>("xrCreateSwapchain")(session, &ci, &depth);
            if (XR_FAILED(xr)) return fail("create depth swapchain", xr);
        }
        XrReferenceSpaceCreateInfo ref{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        ref.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        ref.poseInReferenceSpace.orientation.w = 1.0f;
        xr = api.get<PFN_xrCreateReferenceSpace>("xrCreateReferenceSpace")(session, &ref, &space);
        if (XR_FAILED(xr)) return fail("xrCreateReferenceSpace", xr);
    }

    const auto poll = api.get<PFN_xrPollEvent>("xrPollEvent");
    bool ready = false;
    for (int i = 0; i < 100 && !ready; ++i) {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (poll(api.instance, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto* changed = reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
                ready = changed->state == XR_SESSION_STATE_READY;
            }
            event = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!ready) return fail("session never became READY");

    XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
    begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    xr = api.get<PFN_xrBeginSession>("xrBeginSession")(session, &begin);
    if (XR_FAILED(xr)) return fail("xrBeginSession", xr);
    if (!captureProbe && !check_frame_pacing(api, session)) return fail("frame order or step wake");

    const auto acquire = api.get<PFN_xrAcquireSwapchainImage>("xrAcquireSwapchainImage");
    const auto waitImage = api.get<PFN_xrWaitSwapchainImage>("xrWaitSwapchainImage");
    const auto release = api.get<PFN_xrReleaseSwapchainImage>("xrReleaseSwapchainImage");
    const auto endFrame = api.get<PFN_xrEndFrame>("xrEndFrame");
    std::vector<XrSwapchainImageD3D11KHR> captureImages;
    if (captureProbe) {
        captureImages.assign(3, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        uint32_t imageCount = 0;
        xr = api.get<PFN_xrEnumerateSwapchainImages>("xrEnumerateSwapchainImages")(
            eyes[0], static_cast<uint32_t>(captureImages.size()), &imageCount,
            reinterpret_cast<XrSwapchainImageBaseHeader*>(captureImages.data()));
        if (XR_FAILED(xr) || imageCount != captureImages.size()) return fail("get capture textures", xr);
    }
    const int frameCount = space ? (depth ? 7 : 5) : 3;
    XrFrameState prefetched{XR_TYPE_FRAME_STATE};
    for (int frame = 0; frame < frameCount; ++frame) {
        XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState state{XR_TYPE_FRAME_STATE};
        if (prefetched.predictedDisplayTime) {
            state = prefetched;
            prefetched = XrFrameState{XR_TYPE_FRAME_STATE};
            xr = XR_SUCCESS;
        } else {
            xr = api.get<PFN_xrWaitFrame>("xrWaitFrame")(session, &wi, &state);
        }
        if (XR_FAILED(xr)) return fail("xrWaitFrame", xr);
        XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
        xr = api.get<PFN_xrBeginFrame>("xrBeginFrame")(session, &bi);
        if (XR_FAILED(xr)) return fail("xrBeginFrame", xr);
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = state.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        XrResult expected = XR_SUCCESS;
        XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerProjectionView views[2] = {
            {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
        XrCompositionLayerDepthInfoKHR depths[2] = {
            {XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR}, {XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR}};
        XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
        const XrCompositionLayerBaseHeader* layers[] = {
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer),
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
        if (space) {
            XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
            locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            locate.displayTime = state.predictedDisplayTime;
            locate.space = space;
            XrViewState viewState{XR_TYPE_VIEW_STATE};
            XrView located[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
            uint32_t count = 0;
            xr = api.get<PFN_xrLocateViews>("xrLocateViews")(session, &locate, &viewState, 2, &count, located);
            if (XR_FAILED(xr) || count != 2) return fail("locate stereo views", xr);
            if (frame == 2) {
                const char* command = captureProbe
                    ? "head pos 0.5 1.6 0\ncapture size 64 64\nshot pipelined-frame"
                    : "head pos 0.5 1.6 0";
                if (!send_control_command(command)) return fail("stage next-frame pose");
                xr = api.get<PFN_xrWaitFrame>("xrWaitFrame")(session, &wi, &prefetched);
                if (XR_FAILED(xr)) return fail("pipeline next wait", xr);
                XrView old[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
                xr = api.get<PFN_xrLocateViews>("xrLocateViews")(session, &locate, &viewState, 2, &count, old);
                if (XR_FAILED(xr) || count != 2 || old[0].pose.position.x != located[0].pose.position.x)
                    return fail("pipelined wait changed the preceding frame's pose", xr);
                locate.displayTime = prefetched.predictedDisplayTime;
                XrView newer[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
                xr = api.get<PFN_xrLocateViews>("xrLocateViews")(session, &locate, &viewState, 2, &count, newer);
                if (XR_FAILED(xr) || count != 2 ||
                    std::fabs(newer[0].pose.position.x - located[0].pose.position.x - 0.5f) > 1e-5f)
                    return fail("next-frame pose did not change", xr);
            }
            for (uint32_t eye = 0; eye < 2; ++eye) {
                views[eye].pose = located[eye].pose;
                views[eye].fov = located[eye].fov;
                views[eye].subImage = {eyes[eye], {{0, 0}, {64, 64}}, arraySize == 2 ? eye : 0u};
            }
            layer.space = space;
            layer.viewCount = 2;
            layer.views = views;
            ei.layerCount = 1;
            ei.layers = layers;
            if (frame == 0) {
                expected = XR_ERROR_LAYER_INVALID;   // Neither eye has a released image.
            } else {
                const XrSwapchain chains[] = {eyes[0], arraySize == 1 ? eyes[1] : XR_NULL_HANDLE, depth};
                for (XrSwapchain chain : chains) {
                    if (!chain) continue;
                    uint32_t index = 0;
                    xr = acquire(chain, nullptr, &index);
                    if (XR_FAILED(xr)) return fail("acquire stereo image", xr);
                    if (frame == 1 && release(chain, nullptr) != XR_ERROR_CALL_ORDER_INVALID)
                        return fail("release before wait was accepted");
                    XrSwapchainImageWaitInfo wiImage{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                    wiImage.timeout = 1000000000;
                    xr = waitImage(chain, &wiImage);
                    if (XR_FAILED(xr)) return fail("wait stereo image", xr);
                    if (captureProbe && chain == eyes[0]) {
                        ID3D11DeviceContext* context = nullptr;
                        graphics.d3d11->GetImmediateContext(&context);
                        for (UINT eye = 0; eye < 2; ++eye) {
                            D3D11_RENDER_TARGET_VIEW_DESC desc{};
                            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                            desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                            desc.Texture2DArray.FirstArraySlice = eye;
                            desc.Texture2DArray.ArraySize = 1;
                            ID3D11RenderTargetView* target = nullptr;
                            const HRESULT hr = graphics.d3d11->CreateRenderTargetView(
                                captureImages[index].texture, &desc, &target);
                            if (FAILED(hr)) { context->Release(); return fail("create eye RTV"); }
                            const bool blue = eye == 1 && std::strcmp(argv[4], "distinct") == 0;
                            const float rgba[] = {blue ? 0.0f : 1.0f, 0.0f, blue ? 1.0f : 0.0f, 1.0f};
                            context->ClearRenderTargetView(target, rgba);
                            target->Release();
                        }
                        context->Release();
                    }
                    xr = release(chain, nullptr);
                    if (XR_FAILED(xr)) return fail("release stereo image", xr);
                }
                if (frame == 1) {
                    views[1].subImage.imageRect.offset.x = 1;
                    expected = XR_ERROR_SWAPCHAIN_RECT_INVALID;
                }
                if (captureProbe && frame >= 2) {
                    for (auto& view : views) view.subImage.imageRect = {{3, 5}, {31, 29}};
                    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    quad.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;
                    quad.space = space;
                    quad.pose.orientation.w = 1.0f;
                    quad.pose.position.z = -2.0f;
                    quad.size = {0.5f, 0.25f};
                    quad.subImage = views[1].subImage;
                    ei.layerCount = 2;
                }
                if (depth && frame >= 3) {
                    for (uint32_t eye = 0; eye < 2; ++eye) {
                        depths[eye].subImage = views[eye].subImage;
                        depths[eye].subImage.swapchain = depth;
                        depths[eye].maxDepth = 1.0f;
                        depths[eye].nearZ = 0.1f;
                        depths[eye].farZ = std::numeric_limits<float>::infinity();
                        views[eye].next = &depths[eye];
                    }
                    if (frame == 3) {
                        views[1].next = nullptr;
                        expected = XR_ERROR_LAYER_INVALID;
                    } else if (frame == 4) {
                        depths[1].minDepth = 1.0f;
                        expected = XR_ERROR_LAYER_INVALID;
                    }
                }
            }
        }
        xr = endFrame(session, &ei);
        if (xr != expected) return fail("xrEndFrame did not return expected stereo validation result", xr);
    }
    if (space && !send_control_command("head pos 0 1.6 0")) return fail("restore head pose");

    XrActiveActionSet activeSet{actionSet, XR_NULL_PATH};
    XrActionsSyncInfo syncInfo{XR_TYPE_ACTIONS_SYNC_INFO};
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &activeSet;
    XrActionStateGetInfo getInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    getInfo.action = menuAction;
    getInfo.subactionPath = leftHand;
    const auto syncActions = api.get<PFN_xrSyncActions>("xrSyncActions");
    const auto getBoolean = api.get<PFN_xrGetActionStateBoolean>("xrGetActionStateBoolean");

    if (!send_control_command("btn menu up")) return fail("menu-up command acknowledgement");
    xr = advance_empty_frame(api, session);
    if (XR_FAILED(xr)) return fail("baseline action frame", xr);
    xr = syncActions(session, &syncInfo);
    if (XR_FAILED(xr)) return fail("baseline xrSyncActions", xr);
    XrActionStateBoolean baseline{XR_TYPE_ACTION_STATE_BOOLEAN};
    xr = getBoolean(session, &getInfo, &baseline);
    if (XR_FAILED(xr)) return fail("baseline xrGetActionStateBoolean", xr);
    if (!baseline.isActive || baseline.currentState || baseline.changedSinceLastSync)
        return fail("baseline menu state was not active, up, and unchanged");

    if (!send_control_command("btn menu down")) return fail("menu-down command acknowledgement");
    xr = advance_empty_frame(api, session);
    if (XR_FAILED(xr)) return fail("menu-down action frame", xr);
    XrActionStateBoolean beforeSync{XR_TYPE_ACTION_STATE_BOOLEAN};
    xr = getBoolean(session, &getInfo, &beforeSync);
    if (XR_FAILED(xr)) return fail("pre-sync xrGetActionStateBoolean", xr);
    if (beforeSync.currentState || beforeSync.changedSinceLastSync
        || beforeSync.lastChangeTime != baseline.lastChangeTime)
        return fail("menu state changed before xrSyncActions");
    xr = syncActions(session, &syncInfo);
    if (XR_FAILED(xr)) return fail("menu-down xrSyncActions", xr);
    XrActionStateBoolean pressed{XR_TYPE_ACTION_STATE_BOOLEAN};
    xr = getBoolean(session, &getInfo, &pressed);
    if (XR_FAILED(xr)) return fail("menu-down xrGetActionStateBoolean", xr);
    if (!pressed.isActive || !pressed.currentState || !pressed.changedSinceLastSync
        || pressed.lastChangeTime == 0)
        return fail("menu-down edge was not reported");

    XrActionStateBoolean repeated{XR_TYPE_ACTION_STATE_BOOLEAN};
    xr = getBoolean(session, &getInfo, &repeated);
    if (XR_FAILED(xr)) return fail("repeated xrGetActionStateBoolean", xr);
    if (!repeated.currentState || !repeated.changedSinceLastSync
        || repeated.lastChangeTime != pressed.lastChangeTime)
        return fail("menu edge changed between reads without xrSyncActions");

    xr = syncActions(session, &syncInfo);
    if (XR_FAILED(xr)) return fail("steady xrSyncActions", xr);
    XrActionStateBoolean steady{XR_TYPE_ACTION_STATE_BOOLEAN};
    xr = getBoolean(session, &getInfo, &steady);
    if (XR_FAILED(xr)) return fail("steady xrGetActionStateBoolean", xr);
    if (!steady.currentState || steady.changedSinceLastSync
        || steady.lastChangeTime != pressed.lastChangeTime)
        return fail("unchanged menu state reported another edge");

    if (!send_control_command("btn menu up")) return fail("final menu-up command acknowledgement");
    xr = advance_empty_frame(api, session);
    if (XR_FAILED(xr)) return fail("menu-up action frame", xr);
    xr = syncActions(session, &syncInfo);
    if (XR_FAILED(xr)) return fail("menu-up xrSyncActions", xr);
    XrActionStateBoolean released{XR_TYPE_ACTION_STATE_BOOLEAN};
    xr = getBoolean(session, &getInfo, &released);
    if (XR_FAILED(xr)) return fail("menu-up xrGetActionStateBoolean", xr);
    if (released.currentState || !released.changedSinceLastSync
        || released.lastChangeTime <= pressed.lastChangeTime)
        return fail("menu-up edge was not reported");

    // Two-hand float action. Each hand must read its OWN controller, and a NULL
    // subaction path the larger of the two (the OpenXR rule for a float bound to
    // several sources). Before per-binding state the second suggested binding
    // replaced the first, so the left hand silently read the RIGHT controller -
    // and a two-handed grip test could pass on one hand.
    const auto getFloat = api.get<PFN_xrGetActionStateFloat>("xrGetActionStateFloat");
    const auto readSqueeze = [&](XrPath sub, XrActionStateFloat& st) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = squeezeAction;
        gi.subactionPath = sub;
        st = XrActionStateFloat{XR_TYPE_ACTION_STATE_FLOAT};
        return getFloat(session, &gi, &st);
    };
    struct SqueezeStep {
        const char* command;
        float left, right, any;
    };
    const SqueezeStep squeezeSteps[] = {
        {"grip l 0.8\ngrip r 0", 0.8f, 0.0f, 0.8f},
        {"grip l 0\ngrip r 0.6", 0.0f, 0.6f, 0.6f},
        {"grip l 0.3\ngrip r 0.7", 0.3f, 0.7f, 0.7f},
    };
    for (const SqueezeStep& s : squeezeSteps) {
        if (!send_control_command(s.command)) return fail("squeeze command acknowledgement");
        xr = advance_empty_frame(api, session);
        if (XR_FAILED(xr)) return fail("squeeze action frame", xr);
        xr = syncActions(session, &syncInfo);
        if (XR_FAILED(xr)) return fail("squeeze xrSyncActions", xr);
        XrActionStateFloat l{}, r{}, any{};
        if (XR_FAILED(readSqueeze(leftHand, l)) || XR_FAILED(readSqueeze(rightHand, r))
            || XR_FAILED(readSqueeze(XR_NULL_PATH, any)))
            return fail("squeeze xrGetActionStateFloat");
        if (!l.isActive || !r.isActive || !any.isActive)
            return fail("a bound squeeze subaction was not active");
        if (std::fabs(l.currentState - s.left) > 1e-6f || std::fabs(r.currentState - s.right) > 1e-6f
            || std::fabs(any.currentState - s.any) > 1e-6f) {
            // stderr, like fail(): an early return mid-session can end the process
            // without flushing stdout, and this line is the diagnosis.
            std::fprintf(stderr, "  after [%s]: left=%.3f right=%.3f any=%.3f, expected %.3f %.3f %.3f\n",
                         s.command, l.currentState, r.currentState, any.currentState, s.left,
                         s.right, s.any);
            return fail("two-hand squeeze read the wrong controller");
        }
    }
    // A subaction path the action never declared is rejected by a real runtime.
    XrActionStateFloat undeclared{};
    if (readSqueeze(userHead, undeclared) != XR_ERROR_PATH_UNSUPPORTED)
        return fail("an undeclared subaction path was not rejected");
    XrActiveActionSet scoped[] = {{actionSet, leftHand}, {actionSet, rightHand}};
    XrActionsSyncInfo scopedSync{XR_TYPE_ACTIONS_SYNC_INFO};
    scopedSync.activeActionSets = scoped;
    scopedSync.countActiveActionSets = 1;
    XrActionStateFloat l{}, r{}, any{};
    if (syncActions(session, &scopedSync) != XR_SUCCESS ||
        XR_FAILED(readSqueeze(leftHand, l)) || XR_FAILED(readSqueeze(rightHand, r)) ||
        XR_FAILED(readSqueeze(XR_NULL_PATH, any)) || !l.isActive || r.isActive ||
        r.currentState != 0 || !any.isActive || std::fabs(any.currentState - 0.3f) > 1e-6f)
        return fail("left-only action set leaked right-hand input");
    scopedSync.countActiveActionSets = 2;
    if (syncActions(session, &scopedSync) != XR_SUCCESS ||
        XR_FAILED(readSqueeze(rightHand, r)) || XR_FAILED(readSqueeze(XR_NULL_PATH, any)) ||
        !r.isActive || std::fabs(any.currentState - 0.7f) > 1e-6f)
        return fail("separate hand activations did not combine");
    scopedSync.countActiveActionSets = 1;
    scoped[0].subactionPath = userHead;
    if (syncActions(session, &scopedSync) != XR_ERROR_PATH_UNSUPPORTED)
        return fail("action sync accepted an undeclared subaction path");
    if (!send_control_command("grip l 0\ngrip r 0")) return fail("squeeze reset acknowledgement");

    XrActionsSyncInfo inactiveSync{XR_TYPE_ACTIONS_SYNC_INFO};
    xr = syncActions(session, &inactiveSync);
    if (XR_FAILED(xr)) return fail("inactive-set xrSyncActions", xr);
    XrActionStateBoolean inactive{XR_TYPE_ACTION_STATE_BOOLEAN};
    xr = getBoolean(session, &getInfo, &inactive);
    if (XR_FAILED(xr)) return fail("inactive-set xrGetActionStateBoolean", xr);
    if (inactive.isActive || inactive.currentState || inactive.changedSinceLastSync
        || inactive.lastChangeTime != 0)
        return fail("inactive action did not return zero state");
    XrActionStateFloat inactiveSqueeze{};
    if (XR_FAILED(readSqueeze(leftHand, inactiveSqueeze)) || inactiveSqueeze.isActive
        || inactiveSqueeze.currentState != 0.0f)
        return fail("inactive two-hand action did not return zero state");

    const auto destroySwapchain = api.get<PFN_xrDestroySwapchain>("xrDestroySwapchain");
    if (eyes[0]) destroySwapchain(eyes[0]);
    if (eyes[1] && eyes[1] != eyes[0]) destroySwapchain(eyes[1]);
    if (depth) destroySwapchain(depth);
    if (space) api.get<PFN_xrDestroySpace>("xrDestroySpace")(space);
    api.get<PFN_xrDestroySession>("xrDestroySession")(session);
    api.get<PFN_xrDestroyInstance>("xrDestroyInstance")(api.instance);
    api.instance = XR_NULL_HANDLE;
    if (api.layer) FreeLibrary(api.layer);
    FreeLibrary(api.runtime);
    std::printf("PASS: %s (%s) exercised lifecycle, menu down/up edges and two-hand subactions\n",
                graphics.name.c_str(), sizeof(void*) == 8 ? "x64" : "x86");
    return 0;
}
