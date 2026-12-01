#pragma once
#include <d3d12.h>
#include <dxgi1_6.h>

namespace veyra::gfx {
// Veyra-AMD diagnostics (VEYRA_AMD_PRESENT_CAPTURE=1). Hooks IDXGISwapChain::
// Present/Present1 (shared DXGI vtable) once, for swapchains of the given
// queue's device. Pressing F6 copies the next 12 presented back buffers - with
// XeSS frame generation the real and the generated frames - into
// %USERPROFILE%\Pictures\Veyra\present-<time>\NN.raw (+ .txt header). The copy is
// queued on the presentation queue right before the native Present; nothing
// waits on the CPU in the present path.
bool presentCaptureInstall(ID3D12CommandQueue* queue, IDXGIFactory2* factory);
}
