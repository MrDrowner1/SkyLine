#include "layer.h"
#include "frame.h"
#include "state.h"

#include <d3d11.h>
// The project targets Windows 7, and DirectComposition's interfaces are only declared for Windows 8 and later.
#pragma push_macro("NTDDI_VERSION")
#undef NTDDI_VERSION
#define NTDDI_VERSION 0x06020000
#include <dcomp.h>
#pragma pop_macro("NTDDI_VERSION")

// Everything here runs on the overlay thread.

namespace
{
	ID3D11Device*         device = nullptr;
	IDCompositionDevice*  composition = nullptr;
	IDCompositionTarget*  target = nullptr;
	IDCompositionVisual*  visual = nullptr;
	IDCompositionSurface* surface = nullptr;
	SIZE                  surfaceSize{};
	bool                  unavailable = false;  // not possible here or failed once, not tried again

	template <class T>
	void Release(T*& a_p)
	{
		if (a_p) {
			a_p->Release();
			a_p = nullptr;
		}
	}

	void ReleaseAll()
	{
		if (target) {
			target->SetRoot(nullptr);
			composition->Commit();
		}
		Release(surface);
		Release(visual);
		Release(target);
		Release(composition);
		Release(device);
		surfaceSize = {};
	}

	bool Fail(const char* a_step, HRESULT a_hr)
	{
		logger::info("[{:6.1f} s] No layer over the game window, {} failed ({:08X})", Status::Uptime(), a_step,
			static_cast<std::uint32_t>(a_hr));
		unavailable = true;
		ReleaseAll();
		return false;
	}

	HMODULE SystemModule(const wchar_t* a_name) { return LoadLibraryExW(a_name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); }

	// Windows stretches the layer of a window that isn't per-monitor DPI aware, so without the Windows 10 DPI calls there is no layer.
	bool Unscaled(HWND a_game)
	{
		using WindowDpi_t = UINT(WINAPI*)(HWND);
		using MonitorDpi_t = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
		const auto windowDpi = reinterpret_cast<WindowDpi_t>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
		const auto shcore = SystemModule(L"shcore.dll");
		const auto monitorDpi = shcore ? reinterpret_cast<MonitorDpi_t>(GetProcAddress(shcore, "GetDpiForMonitor")) : nullptr;
		UINT       window = 0, monitor = 0, y = 0;
		if (!windowDpi || !monitorDpi ||
			FAILED(monitorDpi(MonitorFromWindow(a_game, MONITOR_DEFAULTTONEAREST), 0 /* MDT_EFFECTIVE_DPI */, &monitor, &y))) {
			logger::info("No layer over the game window, its DPI scaling can't be read");
			return false;
		}
		window = windowDpi(a_game);
		if (window != monitor) {
			logger::info("No layer over the game window, Windows scales it (dpi {} on a {} dpi monitor)", window, monitor);
			return false;
		}
		return true;
	}

	bool UnderWine() { return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr; }

	// The software device and the composition device, the part that goes through D3D and DXGI.
	bool MakeDevice()
	{
		const auto d3d11 = Frame::SystemD3D11();
		const auto   createDevice = d3d11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(d3d11, "D3D11CreateDevice")) : nullptr;
		const auto   dcomp = SystemModule(L"dcomp.dll");
		using CreateComposition_t = HRESULT(WINAPI*)(IDXGIDevice*, REFIID, void**);
		const auto createComposition = dcomp ? reinterpret_cast<CreateComposition_t>(GetProcAddress(dcomp, "DCompositionCreateDevice")) : nullptr;
		if (!createDevice || !createComposition) {
			logger::info("No layer over the game window, DirectComposition isn't available");
			return false;
		}
		// A software device, since an overlay hooking GPU devices took a GPU one for the game's and drew its notice over the status.
		HRESULT hr = createDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
			&device, nullptr, nullptr);
		if (FAILED(hr)) {
			return Fail("D3D11CreateDevice", hr);
		}
		IDXGIDevice* dxgi = nullptr;
		hr = device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi));
		if (SUCCEEDED(hr)) {
			hr = createComposition(dxgi, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&composition));
			dxgi->Release();
		}
		if (FAILED(hr)) {
			return Fail("DCompositionCreateDevice", hr);
		}
		return true;
	}

	bool Make(HWND a_game)
	{
		const bool early = composition != nullptr;
		unavailable = true;  // until it is made
		if (UnderWine()) {
			logger::info("No layer over the game window under Wine");
			return false;
		}
		if (!Unscaled(a_game)) {
			ReleaseAll();
			return false;
		}
		const double start = Status::Uptime();
		if (!composition && !MakeDevice()) {
			return false;
		}
		// Topmost: above the window's own content and its child windows.
		HRESULT hr = composition->CreateTargetForHwnd(a_game, TRUE, &target);
		if (FAILED(hr)) {
			return Fail("CreateTargetForHwnd", hr);
		}
		hr = composition->CreateVisual(&visual);
		if (SUCCEEDED(hr)) {
			hr = target->SetRoot(visual);
		}
		if (FAILED(hr)) {
			return Fail("CreateVisual", hr);
		}
		unavailable = false;
		logger::info("[{:6.1f} s] Layer over the game window made in {:.3f} s{}", Status::Uptime(), Status::Uptime() - start,
			early ? " (device made earlier)" : "");
		return true;
	}
}

namespace Layer
{
	void Prepare()
	{
		if (!UnderWine()) {
			const double start = Status::Uptime();
			if (MakeDevice()) {
				logger::info("[{:6.1f} s] Layer's device made in {:.3f} s", Status::Uptime(), Status::Uptime() - start);
			}
		}
		SetEvent(Status::layerPrepared);
	}

	bool Show(HWND a_game, const std::vector<std::uint32_t>& a_bgra, SIZE a_size, POINT a_at)
	{
		if (unavailable || a_size.cx <= 0 || a_size.cy <= 0 || a_bgra.size() < static_cast<std::size_t>(a_size.cx) * a_size.cy) {
			return false;
		}
		// A device made while the game makes its own crashed or hung the game in ReShade, so without an early one this waits for the game's.
		if (!target && ((!composition && !Status::gameDevice) || !Make(a_game))) {
			return false;
		}
		HRESULT hr = S_OK;
		if (!surface || surfaceSize.cx != a_size.cx || surfaceSize.cy != a_size.cy) {
			Release(surface);
			hr = composition->CreateSurface(a_size.cx, a_size.cy, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &surface);
			if (SUCCEEDED(hr)) {
				hr = visual->SetContent(surface);
			}
			if (FAILED(hr)) {
				return Fail("CreateSurface", hr);
			}
			surfaceSize = a_size;
		}
		// The whole surface each time, its update area can lie anywhere in a larger texture.
		ID3D11Texture2D* texture = nullptr;
		POINT            offset{};
		hr = surface->BeginDraw(nullptr, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture), &offset);
		if (FAILED(hr)) {
			return Fail("BeginDraw", hr);
		}
		ID3D11DeviceContext* context = nullptr;
		device->GetImmediateContext(&context);
		const D3D11_BOX box{ static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0, static_cast<UINT>(offset.x + a_size.cx),
			static_cast<UINT>(offset.y + a_size.cy), 1 };
		context->UpdateSubresource(texture, 0, &box, a_bgra.data(), a_size.cx * 4, 0);
		Release(context);
		Release(texture);
		hr = surface->EndDraw();
		if (FAILED(hr)) {
			return Fail("EndDraw", hr);
		}
		visual->SetOffsetX(static_cast<float>(a_at.x));
		visual->SetOffsetY(static_cast<float>(a_at.y));
		hr = composition->Commit();
		if (FAILED(hr)) {
			return Fail("Commit", hr);
		}
		return true;
	}

	void Close()
	{
		const bool shown = target != nullptr;
		ReleaseAll();
		if (shown) {
			logger::info("[{:6.1f} s] Layer over the game window closed", Status::Uptime());
		}
	}
}
