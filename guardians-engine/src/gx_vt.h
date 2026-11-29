// gx_vt.h - the interfaces the game calls (Xbox One D3D11.X and DXGI): one vtable of stubs per kind of object, filled
// by gx.cpp vt_init with our implementations slot by slot (SET); a slot without one logs its first calls ("slot N not
// implemented") and returns 0 - E_NOTIMPL on the device, where an unknown slot may be one that makes an object.
// The slot counts are room, not the exact interfaces: the game never calls past the methods it was built with.
#pragma once

enum vt_type {
    VT_DEVICE = 0,      // ID3D11DeviceX
    VT_CONTEXT,         // ID3D11DeviceContextX (immediate and deferred)
    VT_DXGIDEVICE,      // IDXGIDevice
    VT_ADAPTER,         // IDXGIAdapter
    VT_OUTPUT,          // IDXGIOutput
    VT_RESOURCE,        // ID3D11Resource (buffers, textures)
    VT_DMA,             // ID3D11DmaEngineContextX
    VT_COMMANDLIST,     // ID3D11CommandList
    VT_DEVICECHILD,     // ID3D11DeviceChild (shaders, input layouts, class linkage)
    VT_QUERY,           // queries
    VT_VIEW,            // ID3D11View (SRV, UAV, RTV, DSV)
    VT_FACTORY,         // IDXGIFactory
    VT_SWAPCHAIN,       // IDXGISwapChain
    VT_STATE,           // blend / depth-stencil / rasterizer / sampler states
    VT_COMPUTE,         // ID3D11ComputeContextX
    VT_TYPES
};
static const unsigned VT_SLOTS = 288;             // the most any table has room for (gx.cpp g_vt)
static const unsigned vt_count[VT_TYPES] = {128, 288, 32, 32, 32, 32, 64, 32, 32, 32, 32, 48, 48, 32, 96};
static const char *const vt_iface[VT_TYPES] = {"ID3D11DeviceX", "ID3D11DeviceContextX", "IDXGIDevice", "IDXGIAdapter", "IDXGIOutput",
                                                "ID3D11Resource", "ID3D11DmaEngineContextX", "ID3D11CommandList", "ID3D11DeviceChild",
                                                "ID3D11Query", "ID3D11View", "IDXGIFactory", "IDXGISwapChain", "ID3D11State",
                                                "ID3D11ComputeContextX"};
