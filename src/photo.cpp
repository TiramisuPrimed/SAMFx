// SAMFx - Take Photo: saves the finished frame (game + Looks/Effects, without SAM's panel) as a PNG.
// SAM's looks are part of the menu layer, so normal game screenshots miss them. We grab the frame right before
// it goes to the screen (IDXGISwapChain::Present), optionally cut away solid crop mattes, and write a PNG with
// Windows' own image encoder (WIC) on a worker thread.
// Photos go to Documents\My Games\Skyrim Special Edition\Screen Archery.
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <objbase.h>
#include <wincodec.h>

#include <algorithm>
#include <fstream>
#include <cwchar>
#include <atomic>
#include <cmath>
#include <iterator>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "photo.h"

#pragma comment(lib, "ole32.lib")

namespace
{
	// GUIDs written out here so we need no extra import library
	const GUID kCLSID_WICImagingFactory = { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
	const GUID kGUID_ContainerFormatPng = { 0x1b7cfaf4, 0x713f, 0x473c, { 0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf } };
	const GUID kGUID_WICPixelFormat24bppBGR = { 0x6fddc324, 0x4e03, 0x4bfe, { 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c } };
	const GUID kGUID_WICPixelFormat32bppBGRA = { 0x6fddc324, 0x4e03, 0x4bfe, { 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f } };

	using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
	PresentFn         g_origPresent = nullptr;
	bool              g_hooked = false;
	std::atomic<bool> g_pending{ false };
	std::atomic<int>  g_delay{ 0 };  // frames to wait (cursor hidden first)

	// ---- Pop-out Frame: shot A (with frames) + depth, shot B (frames hidden), character pixels taken from B ----
	std::atomic<int> g_popStage{ 0 };  // 0 off, 1 waiting for A, 2 A taken (menu hides frames), 3 waiting for B
	std::atomic<int> g_popWait{ 0 };   // frames spent in stage 2 (safety: give up and save A)
	float            g_popX = -1.0f, g_popY = -1.0f, g_popDist = 0.0f;  // head on screen (0..1, top left) and distance
	float            g_popFar = 0.0f;                                     // farthest skeleton bone from the camera
	std::vector<std::pair<float, float>> g_popPts;                        // skeleton bones on screen: seeds for the fill
	std::vector<float>                   g_popPtD;                        // ...and each bone's distance from the camera
	bool                                 g_popPreferB = false;
	float                                g_popGround = 0.0f;              // height (world Z) of the ground the character stands on
	bool                                 g_popGroundOk = false;
	// photo effects that need the character's outline: background look, outline / glow, sticker
	int                                  g_fxBg = 0, g_fxOl = 0, g_fxOc = 0, g_fxOz = 4;
	bool                                 g_fxStk = false;
	int                                  g_fxRim = 0, g_fxRimC = 0, g_fxRimW = 3, g_fxSpl = 0, g_fxDe = 0, g_fxRef = 0;
	std::vector<std::uint8_t>            g_stk;                           // sticker pixels (BGRA), cut to her
	int                                  g_stkW = 0, g_stkH = 0;
	RE::NiPointer<RE::NiAVObject>        g_popObj;                        // the character's 3D: hidden for one extra frame
	std::vector<float>                   g_popCul;                        // closeness with the character hidden
	int                                  g_depthRev = -1;                 // depth direction found in shot A (-1 unknown)
	std::vector<std::pair<RE::NiPointer<RE::NiAVObject>, bool>> g_popHidden;  // her meshes hidden for the extra frame

	template <class T>
	bool IsCulled(T* a_o)
	{
		if constexpr (requires { a_o->GetAppCulled(); }) return a_o->GetAppCulled();
		else return false;
	}
	template <class T>
	void SetCulled(T* a_o, bool a_on)
	{
		a_o->SetAppCulled(a_on);
	}
	// hide every mesh of the character (the game sets the root's own flag again each frame, the meshes it leaves alone)
	void HideMeshes(RE::NiAVObject* a_o, int a_depth = 0)
	{
		if (!a_o || a_depth > 64) return;
		if (a_o->AsGeometry()) {
			g_popHidden.emplace_back(RE::NiPointer<RE::NiAVObject>(a_o), IsCulled(a_o));
			SetCulled(a_o, true);
			return;
		}
		if (auto* n = a_o->AsNode())
			for (auto& c : n->GetChildren()) HideMeshes(c.get(), a_depth + 1);
	}
	void ShowMeshes()
	{
		for (auto& [o, was] : g_popHidden)
			if (o) SetCulled(o.get(), was);
		g_popHidden.clear();
	}            // no depth: keep shot B (backdrop hides the character in A)
	std::atomic<int> g_popDepth{ 30 };  // how far behind the farthest bone still counts as the character (game units)

	void CursorVisible(bool a_on)
	{
		SKSE::GetTaskInterface()->AddUITask([a_on] {
			auto* ui = RE::UI::GetSingleton();
			if (!ui) return;
			auto menu = ui->GetMenu(RE::BSFixedString("Cursor Menu"));
			if (!menu || !menu->uiMovie) return;
			menu->uiMovie->SetVisible(a_on);
			// the game shows the cursor again when the mouse moves; a transparent cursor stays out of the photo anyway
			menu->uiMovie->SetVariable("_root._alpha", RE::GFxValue(a_on ? 100.0 : 0.0));
		});
	}
	bool              g_crop = false;
	float             g_rect[4] = { -1.0f, -1.0f, -1.0f, -1.0f };  // exact crop window (screen fractions), x0 < 0 = none
	std::wstring      g_path;
	std::atomic<int>  g_copyMode{ 0 };  // 0 off, 1 Full HD, 2 4:5 social
	const wchar_t*    kIni = L"Data\\SAM\\SAMFx.ini";
	std::atomic<int>  g_key{ 0x2D };  // Take Photo hotkey (DirectInput code), default X
	std::atomic<int>  g_mods{ 1 };    // 1 Shift, 2 Ctrl, 4 Alt

	void LoadIni()
	{
		std::wifstream f(kIni);
		std::wstring   line;
		auto           num = [&](const wchar_t* k) -> int {
			const std::size_t n = std::wcslen(k);
			return line.size() > n ? std::wcstol(line.c_str() + n, nullptr, 10) : -1;
		};
		while (std::getline(f, line)) {
			if (line.rfind(L"PhotoCopy=", 0) == 0) g_copyMode = std::clamp(num(L"PhotoCopy="), 0, 2);
			else if (line.rfind(L"PhotoKey=", 0) == 0 && num(L"PhotoKey=") > 0 && num(L"PhotoKey=") < 256) g_key = num(L"PhotoKey=");
			else if (line.rfind(L"PhotoKeyMods=", 0) == 0 && num(L"PhotoKeyMods=") >= 0) g_mods = num(L"PhotoKeyMods=") & 7;
		}
	}
	void SaveIni()
	{
		std::error_code ec;
		std::filesystem::create_directories(std::filesystem::path(kIni).parent_path(), ec);
		std::wofstream f(kIni, std::ios::trunc);
		f << L"PhotoCopy=" << g_copyMode.load() << L"\n";
		f << L"; Take Photo hotkey: DirectInput key code (45 = X) and modifiers (1 Shift, 2 Ctrl, 4 Alt, add them up)\n";
		f << L"PhotoKey=" << g_key.load() << L"\n";
		f << L"PhotoKeyMods=" << g_mods.load() << L"\n";
	}

	std::wstring Wide(const std::string& a_utf8)
	{
		if (a_utf8.empty()) return {};
		const int    n = MultiByteToWideChar(CP_UTF8, 0, a_utf8.c_str(), -1, nullptr, 0);
		std::wstring w(n > 0 ? n - 1 : 0, L'\0');
		if (n > 0) MultiByteToWideChar(CP_UTF8, 0, a_utf8.c_str(), -1, w.data(), n);
		return w;
	}
	std::string Narrow(const std::wstring& a_w)
	{
		if (a_w.empty()) return {};
		const int   n = WideCharToMultiByte(CP_UTF8, 0, a_w.c_str(), -1, nullptr, 0, nullptr, nullptr);
		std::string s(n > 0 ? n - 1 : 0, '\0');
		if (n > 0) WideCharToMultiByte(CP_UTF8, 0, a_w.c_str(), -1, s.data(), n, nullptr, nullptr);
		return s;
	}
	std::wstring Clean(std::wstring a)  // file-name safe
	{
		for (auto& c : a)
			if (wcschr(L"\\/:*?\"<>|", c) || c < 32) c = L'_';
		while (!a.empty() && (a.back() == L' ' || a.back() == L'.')) a.pop_back();
		return a;
	}
	std::mutex        g_lock;

	// ---- find the game's swap chain (member names differ between CommonLib builds) ----
	template <class R>
	void* SwapChainOf(R* a_r)
	{
		if constexpr (requires { a_r->GetRuntimeData().renderWindows[0].swapChain; })
			return reinterpret_cast<void*>(a_r->GetRuntimeData().renderWindows[0].swapChain);
		else if constexpr (requires { a_r->data.renderWindows[0].swapChain; })
			return reinterpret_cast<void*>(a_r->data.renderWindows[0].swapChain);
		else
			return nullptr;
	}

	// ---- cut away solid black / white / grey mattes (crop looks) from the edges ----
	struct Img
	{
		int                       w, h;
		std::vector<std::uint8_t> bgr;  // 3 bytes per pixel
		const std::uint8_t*       at(int x, int y) const { return &bgr[(static_cast<std::size_t>(y) * w + x) * 3]; }
	};
	bool Near(const std::uint8_t* a, const std::uint8_t* b, int t)
	{
		return std::abs(a[0] - b[0]) <= t && std::abs(a[1] - b[1]) <= t && std::abs(a[2] - b[2]) <= t;
	}
	bool Greyish(const std::uint8_t* p) { return std::abs(p[0] - p[1]) <= 10 && std::abs(p[1] - p[2]) <= 10; }
	// a row/column counts as matte if nearly all of it is the matte colour (a few particles or the cursor may cross it)
	bool RowSolid(const Img& m, int y, int x0, int x1, const std::uint8_t* ref)
	{
		int bad = 0;
		const int allow = (std::max)(2, (x1 - x0) * 3 / 100);
		for (int x = x0; x < x1; ++x)
			if (!Near(m.at(x, y), ref, 14) && ++bad > allow) return false;
		return true;
	}
	bool ColSolid(const Img& m, int x, int y0, int y1, const std::uint8_t* ref)
	{
		int bad = 0;
		const int allow = (std::max)(2, (y1 - y0) * 3 / 100);
		for (int y = y0; y < y1; ++y)
			if (!Near(m.at(x, y), ref, 14) && ++bad > allow) return false;
		return true;
	}
	void TrimMattes(const Img& m, int& x0, int& y0, int& x1, int& y1)
	{
		for (int pass = 0; pass < 2; ++pass) {  // twice: bands first, then a crop box inside them
			std::uint8_t ref[3];
			auto take = [&](const std::uint8_t* p) { ref[0] = p[0]; ref[1] = p[1]; ref[2] = p[2]; return Greyish(p); };
			if (take(m.at((x0 + x1) / 2, y0)))
				while (y1 - y0 > 16 && RowSolid(m, y0, x0, x1, ref)) ++y0;
			if (take(m.at((x0 + x1) / 2, y1 - 1)))
				while (y1 - y0 > 16 && RowSolid(m, y1 - 1, x0, x1, ref)) --y1;
			if (take(m.at(x0, (y0 + y1) / 2)))
				while (x1 - x0 > 16 && ColSolid(m, x0, y0, y1, ref)) ++x0;
			if (take(m.at(x1 - 1, (y0 + y1) / 2)))
				while (x1 - x0 > 16 && ColSolid(m, x1 - 1, y0, y1, ref)) --x1;
		}
	}

	bool WritePng(const std::wstring& a_path, const Img& m, int x0, int y0, int x1, int y1)
	{
		const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		bool          ok = false;
		IWICImagingFactory*    fac = nullptr;
		IWICStream*            st = nullptr;
		IWICBitmapEncoder*     enc = nullptr;
		IWICBitmapFrameEncode* fr = nullptr;
		do {
			if (FAILED(CoCreateInstance(kCLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), reinterpret_cast<void**>(&fac)))) break;
			if (FAILED(fac->CreateStream(&st)) || FAILED(st->InitializeFromFilename(a_path.c_str(), GENERIC_WRITE))) break;
			if (FAILED(fac->CreateEncoder(kGUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(st, WICBitmapEncoderNoCache))) break;
			if (FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr))) break;
			const UINT w = static_cast<UINT>(x1 - x0), h = static_cast<UINT>(y1 - y0);
			if (FAILED(fr->SetSize(w, h))) break;
			WICPixelFormatGUID pf = kGUID_WICPixelFormat24bppBGR;
			if (FAILED(fr->SetPixelFormat(&pf))) break;
			std::vector<std::uint8_t> rows(static_cast<std::size_t>(w) * h * 3);
			for (UINT y = 0; y < h; ++y)
				std::memcpy(&rows[static_cast<std::size_t>(y) * w * 3], m.at(x0, y0 + static_cast<int>(y)), static_cast<std::size_t>(w) * 3);
			if (FAILED(fr->WritePixels(h, w * 3, static_cast<UINT>(rows.size()), rows.data()))) break;
			if (FAILED(fr->Commit()) || FAILED(enc->Commit())) break;
			ok = true;
		} while (false);
		if (fr) fr->Release();
		if (enc) enc->Release();
		if (st) st->Release();
		if (fac) fac->Release();
		if (SUCCEEDED(co)) CoUninitialize();
		return ok;
	}

	// 4 bytes per pixel (blue, green, red, alpha): the sticker
	bool WritePngBGRA(const std::wstring& a_path, const std::vector<std::uint8_t>& a_px, int a_w, int a_h)
	{
		const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		bool          ok = false;
		IWICImagingFactory*    fac = nullptr;
		IWICStream*            st = nullptr;
		IWICBitmapEncoder*     enc = nullptr;
		IWICBitmapFrameEncode* fr = nullptr;
		do {
			if (FAILED(CoCreateInstance(kCLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), reinterpret_cast<void**>(&fac)))) break;
			if (FAILED(fac->CreateStream(&st)) || FAILED(st->InitializeFromFilename(a_path.c_str(), GENERIC_WRITE))) break;
			if (FAILED(fac->CreateEncoder(kGUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(st, WICBitmapEncoderNoCache))) break;
			if (FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr))) break;
			if (FAILED(fr->SetSize(static_cast<UINT>(a_w), static_cast<UINT>(a_h)))) break;
			WICPixelFormatGUID pf = kGUID_WICPixelFormat32bppBGRA;
			if (FAILED(fr->SetPixelFormat(&pf))) break;
			std::vector<std::uint8_t> px = a_px;
			if (FAILED(fr->WritePixels(static_cast<UINT>(a_h), static_cast<UINT>(a_w) * 4, static_cast<UINT>(px.size()), px.data()))) break;
			if (FAILED(fr->Commit()) || FAILED(enc->Commit())) break;
			ok = true;
		} while (false);
		if (fr) fr->Release();
		if (enc) enc->Release();
		if (st) st->Release();
		if (fac) fac->Release();
		if (SUCCEEDED(co)) CoUninitialize();
		return ok;
	}

	// ---- smaller copy: box-filtered resize of a region, optionally centre-cropped to a target shape ----
	Img Resized(const Img& m, int x0, int y0, int x1, int y1, int a_w, int a_h)
	{
		Img out{ a_w, a_h, {} };
		out.bgr.resize(static_cast<std::size_t>(a_w) * a_h * 3);
		const double sx = double(x1 - x0) / a_w, sy = double(y1 - y0) / a_h;
		for (int y = 0; y < a_h; ++y) {
			const int ya = y0 + int(y * sy), yb = (std::max)(ya + 1, (std::min)(y1, y0 + int((y + 1) * sy)));
			for (int x = 0; x < a_w; ++x) {
				const int xa = x0 + int(x * sx), xb = (std::max)(xa + 1, (std::min)(x1, x0 + int((x + 1) * sx)));
				unsigned  sum[3] = { 0, 0, 0 }, n = 0;
				for (int yy = ya; yy < yb; ++yy)
					for (int xx = xa; xx < xb; ++xx, ++n) {
						const std::uint8_t* p = m.at(xx, yy);
						sum[0] += p[0]; sum[1] += p[1]; sum[2] += p[2];
					}
				std::uint8_t* o = &out.bgr[(static_cast<std::size_t>(y) * a_w + x) * 3];
				for (int c = 0; c < 3; ++c) o[c] = static_cast<std::uint8_t>(n ? sum[c] / n : 0);
			}
		}
		return out;
	}
	void WriteCopy(const std::wstring& a_path, const Img& m, int x0, int y0, int x1, int y1, int a_mode)
	{
		int w = x1 - x0, h = y1 - y0, tw, th;
		std::wstring suffix;
		if (a_mode == 1) {  // Full HD: 1920 wide, same shape (skipped if the photo is not bigger)
			if (w <= 1920) return;
			tw = 1920;
			th = (std::max)(1, int(double(h) * 1920.0 / w + 0.5));
			suffix = L" (Full HD).png";
		} else {  // 4:5 for social media: centre-cropped to 4:5, 1080x1350
			if (w * 5 > h * 4) { const int nw = h * 4 / 5; x0 += (w - nw) / 2; x1 = x0 + nw; }
			else { const int nh = w * 5 / 4; y0 += (h - nh) / 2; y1 = y0 + nh; }
			tw = 1080;
			th = 1350;
			suffix = L" (4x5).png";
		}
		std::wstring p = a_path;
		if (p.size() > 4) p = p.substr(0, p.size() - 4);
		const Img copy = Resized(m, x0, y0, x1, y1, tw, th);
		if (WritePng(p + suffix, copy, 0, 0, tw, th)) SKSE::log::info("Photo copy saved ({}x{})", tw, th);
		else SKSE::log::warn("Photo: could not write the copy");
	}

	// the game's main depth buffer (member names differ between CommonLib versions)
	template <class R>
	ID3D11Texture2D* DepthTex(R* a_r, int a_i)
	{
		if constexpr (requires { a_r->GetDepthStencilData().depthStencils[0].texture; })
			return reinterpret_cast<ID3D11Texture2D*>(a_r->GetDepthStencilData().depthStencils[a_i].texture);
		else if constexpr (requires { R::GetDepthStencilData().depthStencils[0].texture; })
			return reinterpret_cast<ID3D11Texture2D*>(R::GetDepthStencilData().depthStencils[a_i].texture);
		else if constexpr (requires { a_r->GetRuntimeData().depthStencils[0].texture; })
			return reinterpret_cast<ID3D11Texture2D*>(a_r->GetRuntimeData().depthStencils[a_i].texture);
		else if constexpr (requires { a_r->data.depthStencils[0].texture; })
			return reinterpret_cast<ID3D11Texture2D*>(a_r->data.depthStencils[a_i].texture);
		else
			return nullptr;
	}

	// "closeness" per pixel (0 = sky / far away, bigger = nearer); empty if the depth buffer can't be read
	std::vector<float> ReadDepth(ID3D11Device* a_dev, ID3D11DeviceContext* a_ctx, int a_w, int a_h)
	{
		std::vector<float> out;
		auto*              r = RE::BSGraphics::Renderer::GetSingleton();
		if (!r) return out;
		for (int i = 0; i < 2 && out.empty(); ++i) {  // main depth, then its copy
			ID3D11Texture2D* tex = DepthTex(r, i);
			if (!tex) continue;
			D3D11_TEXTURE2D_DESC d{};
			tex->GetDesc(&d);
			if (d.SampleDesc.Count > 1 || static_cast<int>(d.Width) < a_w / 2 || static_cast<int>(d.Height) < a_h / 2) {
				SKSE::log::info("Photo: depth target {} not usable ({}x{}, {} samples)", i, d.Width, d.Height, d.SampleDesc.Count);
				continue;
			}
			D3D11_TEXTURE2D_DESC sd = d;
			sd.Usage = D3D11_USAGE_STAGING;
			sd.BindFlags = 0;
			sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			sd.MiscFlags = 0;
			sd.MipLevels = 1;
			sd.ArraySize = 1;
			ID3D11Texture2D* st = nullptr;
			if (FAILED(a_dev->CreateTexture2D(&sd, nullptr, &st))) continue;
			a_ctx->CopySubresourceRegion(st, 0, 0, 0, 0, tex, 0, nullptr);
			D3D11_MAPPED_SUBRESOURCE m{};
			if (SUCCEEDED(a_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
				const DXGI_FORMAT f = d.Format;
				const int         bpp = (f == DXGI_FORMAT_R32G8X24_TYPELESS || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) ? 8 :
				                        (f == DXGI_FORMAT_R16_TYPELESS || f == DXGI_FORMAT_D16_UNORM) ? 2 : 4;
				const bool        d24 = f == DXGI_FORMAT_R24G8_TYPELESS || f == DXGI_FORMAT_D24_UNORM_S8_UINT;
				const bool        d16 = bpp == 2;
				const int         dw = static_cast<int>(d.Width), dh = static_cast<int>(d.Height);
				std::vector<float> raw(static_cast<std::size_t>(a_w) * a_h);
				for (int y = 0; y < a_h; ++y) {
					const int  sy = (std::min)(dh - 1, y * dh / a_h);
					const auto* row = static_cast<const std::uint8_t*>(m.pData) + static_cast<std::size_t>(sy) * m.RowPitch;
					for (int x = 0; x < a_w; ++x) {
						const std::uint8_t* q = row + static_cast<std::size_t>((std::min)(dw - 1, x * dw / a_w)) * bpp;
						float v;
						if (d24) { std::uint32_t u; std::memcpy(&u, q, 4); v = (u & 0xFFFFFF) / 16777215.0f; }
						else if (d16) { std::uint16_t u; std::memcpy(&u, q, 2); v = u / 65535.0f; }
						else std::memcpy(&v, q, 4);
						raw[static_cast<std::size_t>(y) * a_w + x] = v;
					}
				}
				a_ctx->Unmap(st, 0);
				// normal depth: far = 1, reversed: far = 0. Compare the screen corners with the middle to tell which.
				// The character is nearer than most of the picture: compare its spot (head or body) with the median depth.
				std::vector<float> grid;
				for (int y = a_h / 16; y < a_h; y += a_h / 8)
					for (int x = a_w / 16; x < a_w; x += a_w / 8) grid.push_back(raw[static_cast<std::size_t>(y) * a_w + x]);
				std::nth_element(grid.begin(), grid.begin() + grid.size() / 2, grid.end());
				const float median = grid[grid.size() / 2];
				const int   rx = std::clamp(int((g_popX >= 0.0f ? g_popX : 0.5f) * a_w), 0, a_w - 1);
				const int   ry = std::clamp(int((g_popY >= 0.0f ? g_popY : 0.5f) * a_h), 0, a_h - 1);
				const bool  reversed = g_depthRev >= 0 ? g_depthRev == 1 : raw[static_cast<std::size_t>(ry) * a_w + rx] > median;
				g_depthRev = reversed ? 1 : 0;
				out.resize(raw.size());
				for (std::size_t k = 0; k < raw.size(); ++k) out[k] = reversed ? raw[k] : 1.0f - raw[k];
				SKSE::log::info("Photo: depth buffer {} read ({}x{}, format {}{})", i, dw, dh, static_cast<int>(f), reversed ? ", reversed" : "");
			}
			st->Release();
		}
		if (out.empty()) SKSE::log::warn("Photo: depth buffer not readable - Pop-out Frame skipped");
		return out;
	}

	Img              g_popA;     // shot A, kept until shot B arrives
	Img              g_popB;     // shot B, kept while the character is hidden for a frame
	std::vector<float> g_popC;   // its closeness

	// ---- photo effects on the finished picture, using her outline (mask) ----
	// a: shot A (with every overlay), b: shot B (frames hidden), out: the composite, mask: her pixels
	void PhotoFx(Img& out, const Img& a, const Img& b, const std::vector<std::uint8_t>& mask)
	{
		if (!g_fxBg && !g_fxOl && !g_fxStk && !g_fxRim && !g_fxSpl && !g_fxDe && !g_fxRef) return;
		const int w = out.w, h = out.h;
		const std::size_t N = static_cast<std::size_t>(w) * h;
		std::vector<float> al(N, 0.0f);  // how much of a pixel is her (soft edge)
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x) {
				int c = 0, t = 0;
				for (int yy = (std::max)(0, y - 1); yy <= (std::min)(h - 1, y + 1); ++yy)
					for (int xx = (std::max)(0, x - 1); xx <= (std::min)(w - 1, x + 1); ++xx, ++t) c += mask[static_cast<std::size_t>(yy) * w + xx];
				al[static_cast<std::size_t>(y) * w + x] = float(c) / float(t);
			}
		// shared: does an overlay or frame cover this pixel (shot A differs a lot from shot B there)?
		const auto overlay = [&](std::size_t k) {
			int d = 0;
			for (int c = 0; c < 3; ++c) d = (std::max)(d, std::abs(int(a.bgr[k * 3 + c]) - int(b.bgr[k * 3 + c])));
			return (std::min)(1.0f, d * 4.0f / 255.0f);
		};
		static const std::uint8_t pal[10][3] = { { 255, 255, 255 }, { 0, 0, 0 }, { 80, 190, 240 }, { 70, 60, 230 }, { 200, 140, 255 },
			{ 255, 90, 200 }, { 255, 140, 60 }, { 255, 230, 90 }, { 120, 230, 110 }, { 40, 160, 255 } };  // BGR
		const float u = h / 360.0f;
		// box blur of a float layer (sum table, any radius at the same cost)
		const auto boxBlur = [&](const std::vector<float>& src, int r) {
			std::vector<double> I(static_cast<std::size_t>(w + 1) * (h + 1), 0.0);
			for (int y = 0; y < h; ++y) {
				double row = 0.0;
				for (int x = 0; x < w; ++x) {
					row += src[static_cast<std::size_t>(y) * w + x];
					I[static_cast<std::size_t>(y + 1) * (w + 1) + x + 1] = I[static_cast<std::size_t>(y) * (w + 1) + x + 1] + row;
				}
			}
			std::vector<float> o(N);
			for (int y = 0; y < h; ++y) {
				const int ya = (std::max)(0, y - r), yb = (std::min)(h, y + r + 1);
				for (int x = 0; x < w; ++x) {
					const int xa = (std::max)(0, x - r), xb = (std::min)(w, x + r + 1);
					const double sum = I[static_cast<std::size_t>(yb) * (w + 1) + xb] - I[static_cast<std::size_t>(ya) * (w + 1) + xb] -
					                   I[static_cast<std::size_t>(yb) * (w + 1) + xa] + I[static_cast<std::size_t>(ya) * (w + 1) + xa];
					o[static_cast<std::size_t>(y) * w + x] = static_cast<float>(sum / (double(yb - ya) * (xb - xa)));
				}
			}
			return o;
		};
		// her box on screen
		int bx0 = w, by0 = h, bx1 = -1, by1 = -1;
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				if (mask[static_cast<std::size_t>(y) * w + x]) { bx0 = (std::min)(bx0, x); bx1 = (std::max)(bx1, x); by0 = (std::min)(by0, y); by1 = (std::max)(by1, y); }
		if (bx1 < bx0) return;
		const auto lum = [](const std::uint8_t* p) { return 0.114f * p[0] + 0.587f * p[1] + 0.299f * p[2]; };

		// A) double exposure: the scene inside her silhouette, plain paper around her
		if (g_fxDe) {
			// the scene: the half of the picture with less of her in it, fitted over her box
			std::size_t mL = 0, mR = 0;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x) (x < w / 2 ? mL : mR) += mask[static_cast<std::size_t>(y) * w + x];
			const int   sx0 = mL <= mR ? 0 : w / 2, sw = w / 2;
			const float bw = float(bx1 - bx0 + 1), bh = float(by1 - by0 + 1);
			const float sc = (std::max)(bw / sw, bh / h);  // cover
			const float ox = (sw * sc - bw) * 0.5f, oy = (h * sc - bh) * 0.5f;
			const std::vector<float> soft = boxBlur(al, (std::max)(2, int(2.0f * u)));
			const float paper = g_fxDe == 2 ? 0.0f : 255.0f;
			// stretch the scene's levels (a dark night scene would vanish otherwise) and find her own range
			float smin[3] = { 255, 255, 255 }, smax[3] = { 0, 0, 0 }, lmin = 255.0f, lmax = 0.0f;
			for (int y = 0; y < h; y += 2)
				for (int x = sx0; x < sx0 + sw; x += 2) {
					const std::uint8_t* p = &b.bgr[(static_cast<std::size_t>(y) * w + x) * 3];
					for (int c = 0; c < 3; ++c) { smin[c] = (std::min)(smin[c], float(p[c])); smax[c] = (std::max)(smax[c], float(p[c])); }
				}
			for (std::size_t k = 0; k < N; k += 3)
				if (mask[k]) { const float l = lum(&b.bgr[k * 3]); lmin = (std::min)(lmin, l); lmax = (std::max)(lmax, l); }
			const float smn = (std::min)({ smin[0], smin[1], smin[2] }), smx = (std::max)({ smax[0], smax[1], smax[2] });
			const float sr = (std::max)(20.0f, smx - smn), lr = (std::max)(20.0f, lmax - lmin);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x) {
					const std::size_t k = static_cast<std::size_t>(y) * w + x;
					const float       ov = overlay(k);
					if (ov >= 1.0f) continue;
					float A = soft[k];
					if (A > 0.0f) {  // fade out towards her feet
						const float t = (y - by0) / bh;
						if (t > 0.7f) A *= (std::max)(0.0f, 1.0f - (t - 0.7f) / 0.3f);
					}
					const int sxp = std::clamp(sx0 + int((x - bx0 + ox) / sc), 0, w - 1);
					const int syp = std::clamp(int((y - by0 + oy) / sc), 0, h - 1);
					const std::uint8_t* sp = &b.bgr[(static_cast<std::size_t>(syp) * w + sxp) * 3];
					const std::uint8_t* hp = &b.bgr[k * 3];
					std::uint8_t*       q = &out.bgr[k * 3];
					// her dark parts (eyes, hair, outline of the face) stay her, her light parts show the scene
					const float ln = std::clamp((lum(hp) - lmin) / lr, 0.0f, 1.0f);
					const float m = std::clamp(0.08f + 0.6f * (1.0f - ln) * (1.0f - ln) * (1.0f - ln), 0.0f, 1.0f);
					for (int c = 0; c < 3; ++c) {
						const float sce = std::clamp((sp[c] - smn) / sr * 255.0f, 0.0f, 255.0f);
						const float her = g_fxDe == 2 ? hp[c] : (std::min)(255.0f, lmin + (hp[c] - lmin) * 1.0f);
						const float in = sce + (her - sce) * m;
						const float v = paper + (in - paper) * A;
						q[c] = static_cast<std::uint8_t>(std::clamp(q[c] + (v - q[c]) * (1.0f - ov), 0.0f, 255.0f));
					}
				}
			SKSE::log::info("Photo: double exposure {}", g_fxDe);
		}

		// B) colour splash: black and white except one colour
		if (g_fxSpl && !g_fxDe) {
			static const float hues[9] = { 0, 0, 30, 55, 120, 185, 225, 275, 320 };
			const float        target = hues[std::clamp(g_fxSpl, 1, 8)];
			for (std::size_t k = 0; k < N; ++k) {
				const float ov = overlay(k);
				if (ov >= 1.0f) continue;
				std::uint8_t* q = &out.bgr[k * 3];
				const float   B = q[0], G = q[1], R = q[2];
				const float   mx = (std::max)({ R, G, B }), mn = (std::min)({ R, G, B }), d = mx - mn;
				float         keep = 0.0f;
				if (d > 1.0f && mx > 10.0f) {
					float hu = mx == R ? 60.0f * std::fmod((G - B) / d + 6.0f, 6.0f) : mx == G ? 60.0f * ((B - R) / d + 2.0f) : 60.0f * ((R - G) / d + 4.0f);
					float dh = std::abs(hu - target);
					dh = (std::min)(dh, 360.0f - dh);
					const float sat = d / mx;
					keep = std::clamp(1.0f - (dh - 15.0f) / 20.0f, 0.0f, 1.0f) * std::clamp((sat - 0.12f) / 0.15f, 0.0f, 1.0f);
				}
				const float l = lum(q), wgt = (1.0f - keep) * (1.0f - ov);
				for (int c = 0; c < 3; ++c) q[c] = static_cast<std::uint8_t>(std::clamp(q[c] + (l - q[c]) * wgt, 0.0f, 255.0f));
			}
			SKSE::log::info("Photo: colour splash {}", g_fxSpl);
		}

		// C) shadow on the floor behind her and / or a mirror reflection under her feet
		if (g_fxRef && !g_fxDe) {
			const int foot = by1;
			const float hgt = float((std::max)(1, by1 - by0));
			if (g_fxRef == 1 || g_fxRef == 3) {
				std::vector<float> sh(N, 0.0f);
				for (int y = by0; y <= by1; ++y)
					for (int x = bx0; x <= bx1; ++x) {
						const std::size_t k = static_cast<std::size_t>(y) * w + x;
						if (al[k] <= 0.0f) continue;
						const float up = float(foot - y);
						const int   ty = foot - int(up * 0.22f), tx = x + int(up * 0.45f);
						if (tx < 0 || tx >= w || ty < 0 || ty >= h) continue;
						float& v = sh[static_cast<std::size_t>(ty) * w + tx];
						v = (std::max)(v, al[k] * (1.0f - 0.5f * up / hgt));  // fainter far from the feet
					}
				sh = boxBlur(sh, (std::max)(2, int(1.5f * u)));
				sh = boxBlur(sh, (std::max)(2, int(1.5f * u)));
				for (std::size_t k = 0; k < N; ++k) {
					const float f = sh[k] * 0.7f * (1.0f - al[k]) * (1.0f - overlay(k));
					if (f <= 0.0f) continue;
					std::uint8_t* q = &out.bgr[k * 3];
					for (int c = 0; c < 3; ++c) q[c] = static_cast<std::uint8_t>(q[c] * (1.0f - f));
				}
			}
			if (g_fxRef >= 2) {
				for (int y = foot + 1; y < h; ++y) {
					const int sy = 2 * foot - y;
					if (sy < by0) break;
					const float fade = 0.32f * std::pow((std::max)(0.0f, 1.0f - float(y - foot) / (hgt * 0.6f)), 2.0f);
					for (int x = bx0; x <= bx1; ++x) {
						const std::size_t k = static_cast<std::size_t>(y) * w + x, ks = static_cast<std::size_t>(sy) * w + x;
						const float       f = al[ks] * fade * (1.0f - al[k]) * (1.0f - overlay(k));
						if (f <= 0.0f) continue;
						std::uint8_t*       q = &out.bgr[k * 3];
						const std::uint8_t* src = &b.bgr[ks * 3];
						for (int c = 0; c < 3; ++c) q[c] = static_cast<std::uint8_t>(q[c] + (src[c] - q[c]) * f);
					}
				}
			}
			SKSE::log::info("Photo: shadow / reflection {}", g_fxRef);
		}

		// D) rim light: light wrapping around the edge of her that faces the light, fading inwards
		if (g_fxRim) {
			const std::uint8_t* col = pal[std::clamp(g_fxRimC, 0, 9)];
			const float         R = (std::max)(3.0f, std::clamp(g_fxRimW, 1, 10) * 1.3f * u);  // how far the light reaches in
			// distance inside her to her edge (chamfer 3-4, in thirds of a pixel)
			const int cap = int(R * 3.0f) + 6;
			std::vector<std::uint16_t> d(N);
			for (std::size_t k = 0; k < N; ++k) d[k] = mask[k] ? static_cast<std::uint16_t>(cap) : 0;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x) {
					std::uint16_t& v = d[static_cast<std::size_t>(y) * w + x];
					if (!v) continue;
					if (x > 0) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y) * w + x - 1] + 3));
					if (y > 0) {
						v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y - 1) * w + x] + 3));
						if (x > 0) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y - 1) * w + x - 1] + 4));
						if (x < w - 1) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y - 1) * w + x + 1] + 4));
					}
				}
			for (int y = h - 1; y >= 0; --y)
				for (int x = w - 1; x >= 0; --x) {
					std::uint16_t& v = d[static_cast<std::size_t>(y) * w + x];
					if (!v) continue;
					if (x < w - 1) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y) * w + x + 1] + 3));
					if (y < h - 1) {
						v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y + 1) * w + x] + 3));
						if (x < w - 1) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y + 1) * w + x + 1] + 4));
						if (x > 0) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y + 1) * w + x - 1] + 4));
					}
				}
			// which way her edge faces: the slope of her blurred outline
			const std::vector<float> bm = boxBlur(al, (std::max)(2, int(R * 0.6f)));
			const auto at = [&](int xx, int yy) { return bm[static_cast<std::size_t>(std::clamp(yy, 0, h - 1)) * w + std::clamp(xx, 0, w - 1)]; };
			const int  st = (std::max)(1, int(R * 0.3f));
			for (int y = by0; y <= by1; ++y)
				for (int x = bx0; x <= bx1; ++x) {
					const std::size_t k = static_cast<std::size_t>(y) * w + x;
					if (!mask[k]) continue;
					const float dist = d[k] / 3.0f;
					if (dist >= R) continue;
					float nx = at(x - st, y) - at(x + st, y), ny = at(x, y - st) - at(x, y + st);  // points out of her
					const float len = std::sqrt(nx * nx + ny * ny);
					if (len < 1e-4f) continue;
					nx /= len;
					ny /= len;
					float face = 0.0f;
					if (g_fxRim == 1 || g_fxRim == 3) face = (std::max)(face, -nx);
					if (g_fxRim == 2 || g_fxRim == 3) face = (std::max)(face, nx);
					if (g_fxRim == 4) face = (std::max)(face, -ny);
					face = std::clamp((face - 0.1f) / 0.7f, 0.0f, 1.0f);
					if (face <= 0.0f) continue;
					const float fall = 1.0f - dist / R;
					float       e = face * fall * fall * 0.85f;
					if (dist < 1.0f) e *= 0.6f;  // the very edge pixel is half background
					std::uint8_t* q = &out.bgr[k * 3];
					const float   l = lum(q) / 255.0f;
					for (int c = 0; c < 3; ++c)  // light adds to her colours (a bit more on lit skin than on dark cloth)
						q[c] = static_cast<std::uint8_t>((std::min)(255.0f, q[c] + col[c] * e * (0.55f + 0.45f * l)));
				}
			SKSE::log::info("Photo: rim light {} colour {} width {}", g_fxRim, g_fxRimC, g_fxRimW);
		}

		// 1) background look: only the world changes - frames and overlays (where shot A differs a lot from shot B) stay
		if (g_fxBg && !g_fxDe) {
			const auto look = [&](const std::uint8_t* p, float o[3]) {
				const float l = 0.114f * p[0] + 0.587f * p[1] + 0.299f * p[2];
				switch (g_fxBg) {
				case 1: case 5: o[0] = o[1] = o[2] = l; break;                         // black and white
				case 2: for (int c = 0; c < 3; ++c) o[c] = p[c] * 0.55f; break;      // darker
				case 3: o[0] = o[1] = o[2] = l * 0.55f; break;                       // black and white, darker
				case 4: o[0] = l * 0.78f; o[1] = l * 0.95f; o[2] = l * 1.08f; break; // sepia
				default: for (int c = 0; c < 3; ++c) o[c] = p[c];
				}
			};
			for (std::size_t k = 0; k < N; ++k) {
				const std::uint8_t* pb = &b.bgr[k * 3];
				const std::uint8_t* pa = &a.bgr[k * 3];
				float wgt;
				if (g_fxBg == 5) wgt = al[k];  // "her in black and white, the world in colour"
				else {
					int d = 0;
					for (int c = 0; c < 3; ++c) d = (std::max)(d, std::abs(int(pa[c]) - int(pb[c])));
					const float ov = (std::min)(1.0f, d * 4.0f / 255.0f);  // an overlay covers this pixel
					wgt = (1.0f - al[k]) * (1.0f - ov);
				}
				if (wgt <= 0.0f) continue;
				float o[3];
				look(pb, o);
				std::uint8_t* q = &out.bgr[k * 3];
				for (int c = 0; c < 3; ++c) q[c] = static_cast<std::uint8_t>(std::clamp(q[c] + (o[c] - pb[c]) * wgt, 0.0f, 255.0f));
			}
			SKSE::log::info("Photo: background look {}", g_fxBg);
		}
		// 2) outline or glow around her (on top of the background and frames, under her)
		std::vector<float> ol;
		if (g_fxOl) {
			const std::uint8_t* col = pal[std::clamp(g_fxOc, 0, 9)];
			const float sz = static_cast<float>(std::clamp(g_fxOz, 1, 10));
			const float line = (g_fxOl == 2 ? 0.6f : g_fxOl == 3 ? 0.5f : 0.0f) * sz * u;
			const float glow = (g_fxOl == 1 || g_fxOl == 3) ? 3.0f * sz * u : 0.0f;
			const float R = (std::max)(line + 1.0f, glow);
			// distance to her (chamfer 3-4, in thirds of a pixel), only out to R
			const int cap = int(R * 3.0f) + 6;
			std::vector<std::uint16_t> d(N, static_cast<std::uint16_t>(cap));
			for (std::size_t k = 0; k < N; ++k) if (al[k] >= 0.5f) d[k] = 0;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x) {
					std::uint16_t& v = d[static_cast<std::size_t>(y) * w + x];
					if (x > 0) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y) * w + x - 1] + 3));
					if (y > 0) {
						v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y - 1) * w + x] + 3));
						if (x > 0) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y - 1) * w + x - 1] + 4));
						if (x < w - 1) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y - 1) * w + x + 1] + 4));
					}
				}
			for (int y = h - 1; y >= 0; --y)
				for (int x = w - 1; x >= 0; --x) {
					std::uint16_t& v = d[static_cast<std::size_t>(y) * w + x];
					if (x < w - 1) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y) * w + x + 1] + 3));
					if (y < h - 1) {
						v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y + 1) * w + x] + 3));
						if (x < w - 1) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y + 1) * w + x + 1] + 4));
						if (x > 0) v = (std::min)(v, static_cast<std::uint16_t>(d[static_cast<std::size_t>(y + 1) * w + x - 1] + 4));
					}
				}
			ol.assign(N, 0.0f);
			for (std::size_t k = 0; k < N; ++k) {
				const float dist = d[k] / 3.0f;
				if (dist >= R + 1.0f) continue;
				float o = 0.0f;
				if (line > 0.0f) o = std::clamp(line + 1.0f - dist, 0.0f, 1.0f);
				if (glow > 0.0f) { const float g = (std::max)(0.0f, 1.0f - dist / glow); o = (std::max)(o, g * g * 0.85f); }
				o *= 1.0f - al[k];
				if (o <= 0.0f) continue;
				ol[k] = o;
				std::uint8_t* q = &out.bgr[k * 3];
				for (int c = 0; c < 3; ++c) q[c] = static_cast<std::uint8_t>(q[c] + (col[c] - q[c]) * o);
			}
			SKSE::log::info("Photo: outline style {} colour {} size {}", g_fxOl, g_fxOc, g_fxOz);
		}
		// 3) sticker: her (and the outline) on a see-through background, cut close
		if (g_fxStk) {
			int x0 = w, y0 = h, x1 = -1, y1 = -1;
			const auto alpha = [&](std::size_t k) { return (std::max)(al[k], ol.empty() ? 0.0f : ol[k]); };
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					if (alpha(static_cast<std::size_t>(y) * w + x) > 0.0f) { x0 = (std::min)(x0, x); x1 = (std::max)(x1, x); y0 = (std::min)(y0, y); y1 = (std::max)(y1, y); }
			if (x1 >= x0) {
				x0 = (std::max)(0, x0 - 4); y0 = (std::max)(0, y0 - 4); x1 = (std::min)(w - 1, x1 + 4); y1 = (std::min)(h - 1, y1 + 4);
				g_stkW = x1 - x0 + 1;
				g_stkH = y1 - y0 + 1;
				g_stk.assign(static_cast<std::size_t>(g_stkW) * g_stkH * 4, 0);
				for (int y = y0; y <= y1; ++y)
					for (int x = x0; x <= x1; ++x) {
						const std::size_t k = static_cast<std::size_t>(y) * w + x;
						const float        A = alpha(k);
						if (A <= 0.0f) continue;
						// her own colours from shot B (no frame in front of her), the outline from the picture
						const std::uint8_t* src = al[k] >= 0.5f ? &b.bgr[k * 3] : &out.bgr[k * 3];
						std::uint8_t*       q = &g_stk[(static_cast<std::size_t>(y - y0) * g_stkW + (x - x0)) * 4];
						q[0] = src[0]; q[1] = src[1]; q[2] = src[2];
						q[3] = static_cast<std::uint8_t>(A * 255.0f + 0.5f);
					}
			}
		}
	}

	// character pixels (depth near the head or nearer) from B, the rest from A; 1-pixel soft edge
	void PopComposite(Img& a_b)
	{
		const Img& a = g_popA;
		if (g_popC.empty() || a.w != a_b.w || a.h != a_b.h || g_popX < 0.0f) {
			SKSE::log::warn("Photo: character not found in the depth buffer - saving the {} shot", g_popPreferB ? "second" : "first");
			if (!g_popPreferB) a_b = a;
			return;
		}
		const int w = a.w, h = a.h;
		const int hx = std::clamp(int(g_popX * w), 0, w - 1), hy = std::clamp(int(g_popY * h), 0, h - 1);
		float     head = 0.0f;  // nearest surface around the head = the face
		const int rad = (std::max)(4, w / 300);
		for (int y = (std::max)(0, hy - rad); y <= (std::min)(h - 1, hy + rad); ++y)
			for (int x = (std::max)(0, hx - rad); x <= (std::min)(w - 1, hx + rad); ++x) head = (std::max)(head, g_popC[static_cast<std::size_t>(y) * w + x]);
		if (head <= 0.0f) {
			SKSE::log::warn("Photo: character not found in the depth buffer - saving the {} shot", g_popPreferB ? "second" : "first");
			if (!g_popPreferB) a_b = a;
			return;
		}
		// closeness ~ 1 / distance: everything up to popDepth behind the farthest bone (or nearer) may be the character
		const float farBone = (std::max)(g_popFar, g_popDist);
		const float th = head * g_popDist / (farBone + static_cast<float>(g_popDepth));
		std::vector<std::uint8_t> pass(static_cast<std::size_t>(w) * h);
		// Best: the same view once more with the character hidden. Whatever got farther away there was her -
		// exactly her, with wings, tail, hair and weapons, and never the floor or a wall she touches.
		bool diff = g_popCul.size() == g_popC.size();
		if (diff) {
			std::size_t n = 0;
			for (std::size_t k = 0; k < pass.size(); ++k) {
				pass[k] = g_popC[k] > g_popCul[k] * 1.01f + 1e-6f ? 1 : 0;
				n += pass[k];
			}
			// check: her body bones must have changed there (else hiding her didn't work - use the old way)
			std::size_t on = 0, all = 0;
			const bool  info = g_popPtD.size() == g_popPts.size() * 9;
			for (std::size_t i = 0; i < g_popPts.size(); ++i) {
				if (info && g_popPtD[i * 9 + 8] < 0.5f) continue;
				const int bx = int(g_popPts[i].first * w), by = int(g_popPts[i].second * h);
				if (bx < 0 || by < 0 || bx >= w || by >= h) continue;
				++all;
				on += pass[static_cast<std::size_t>(by) * w + bx];
			}
			SKSE::log::info("Photo: character measured with her hidden for a frame ({:.1f}% of the picture, {} of {} body bones)",
				100.0 * n / pass.size(), on, all);
			if (all == 0 || on * 4 < all) {
				SKSE::log::warn("Photo: hiding the character did not work - using the skeleton instead");
				diff = false;
			}
		}
		if (!diff)
			for (std::size_t k = 0; k < pass.size(); ++k) pass[k] = g_popC[k] >= th ? 1 : 0;
		// The character is the skeleton plus a little around it: every bone is a capsule from its parent bone,
		// as wide as body, hair and clothes reach there (small for hands and feet). Inside it a pixel may only be a
		// little behind that bone. So a pillar the hand rests on, the floor under the feet or a tree right behind
		// the head stay out, even when they are as near as the character.
		constexpr std::size_t kInfo = 9;
		const std::size_t     nb = g_popPts.size();
		if (!diff && nb && g_popPtD.size() == nb * kInfo) {
			auto        I = [&](std::size_t i, std::size_t f) { return g_popPtD[i * kInfo + f]; };
			const float margin = static_cast<float>(g_popDepth) + 20.0f;
			// pixels per game unit at distance 1, from pairs of bones (foreshortening only lowers it: take a high one)
			std::vector<float> ks;
			const std::size_t  step = nb / 60 > 0 ? nb / 60 : 1;
			for (std::size_t i = 0; i < nb; i += step)
				for (std::size_t j = i + step; j < nb; j += step) {
					const float wx = I(i, 1) - I(j, 1), wy = I(i, 2) - I(j, 2), wz = I(i, 3) - I(j, 3);
					const float wd = std::sqrt(wx * wx + wy * wy + wz * wz);
					if (wd < 15.0f || I(i, 8) < 0.5f || I(j, 8) < 0.5f) continue;   // body bones only: physics nodes can sit oddly
					const float pd = std::hypot((g_popPts[i].first - g_popPts[j].first) * w, (g_popPts[i].second - g_popPts[j].second) * h);
					ks.push_back(pd * 0.5f * (I(i, 0) + I(j, 0)) / wd);
				}
			float K = h * 0.96f;  // about a 55 degree view if the skeleton can't tell
			if (ks.size() >= 5) {
				std::sort(ks.begin(), ks.end());
				K = ks[ks.size() * 9 / 10];
			}
			std::vector<float> lim(pass.size(), 0.0f);
			int                empty = 0;
			const int          er = (std::max)(2, w / 500);
			for (std::size_t i = 0; i < nb; ++i) {
				const float reach = I(i, 4), d1 = I(i, 0), d0 = I(i, 7);
				if (reach <= 0.0f || d1 <= 0.0f || d0 <= 0.0f) continue;
				const float x1 = g_popPts[i].first * w, y1 = g_popPts[i].second * h;
				// a wing / tail / physics bone with nothing drawn at it (the skeleton has wing bones even without
				// wings): only the background shows there, so it gets no tube
				if (I(i, 8) < 0.5f) {
					const int ex = int(x1), ey = int(y1);
					float     cm = 0.0f;
					for (int yy = (std::max)(0, ey - er); yy <= (std::min)(h - 1, ey + er); ++yy)
						for (int xx = (std::max)(0, ex - er); xx <= (std::min)(w - 1, ex + er); ++xx)
							cm = (std::max)(cm, g_popC[static_cast<std::size_t>(yy) * w + xx]);
					if (cm < head * g_popDist / (d1 + 15.0f)) { ++empty; continue; }
				}
				float       x0 = I(i, 5) * w, y0 = I(i, 6) * h;
				if (std::hypot(x0 - x1, y0 - y1) > 0.6f * (std::max)(w, h)) { x0 = x1; y0 = y1; }  // implausibly long: no tube
				const float r = K * reach / (std::min)(d0, d1);  // widest end, in pixels
				const int   bx0 = (std::max)(0, int((std::min)(x0, x1) - r)), bx1 = (std::min)(w - 1, int((std::max)(x0, x1) + r));
				const int   by0 = (std::max)(0, int((std::min)(y0, y1) - r)), by1 = (std::min)(h - 1, int((std::max)(y0, y1) + r));
				const float sx = x1 - x0, sy = y1 - y0, sl = sx * sx + sy * sy;
				for (int y = by0; y <= by1; ++y)
					for (int x = bx0; x <= bx1; ++x) {
						const float t = sl > 0.0f ? std::clamp(((x - x0) * sx + (y - y0) * sy) / sl, 0.0f, 1.0f) : 1.0f;
						const float dx = x - (x0 + t * sx), dy = y - (y0 + t * sy), dd = dx * dx + dy * dy;
						const float bd = d0 + t * (d1 - d0), rr = K * reach / bd;
						const std::size_t k = static_cast<std::size_t>(y) * w + x;
						if (dd > rr * rr) continue;
						// several tubes can cover a pixel (body, hair, wings): the most lenient one counts, so a bone
						// sitting in front of the body never cuts holes into it
						const float L = head * g_popDist / (bd + margin);  // closeness of a surface 'margin' behind the bone
						if (lim[k] <= 0.0f || L < lim[k]) lim[k] = L;
					}
			}
			std::size_t cut = 0;
			for (std::size_t k = 0; k < pass.size(); ++k)
				if (pass[k] && (lim[k] <= 0.0f || g_popC[k] < lim[k])) { pass[k] = 0; ++cut; }
			if (empty) SKSE::log::info("Photo: {} attached bones with nothing drawn at them skipped", empty);
			SKSE::log::info("Photo: {:.1f}% of the picture left out as background around the character", 100.0 * cut / pass.size());

			// The ground: nothing below the floor she stands on is part of her, however close it is to her feet.
			// Every pixel's height in the world follows from its depth and place on screen; how exactly is
			// fitted to the body bones, whose heights are known.
			if (g_popGroundOk) {
				const auto viewZ = [&](float a_d, float a_x, float a_y) {  // distance from the camera -> depth along the view
					const float ux = (a_x - 0.5f * w) / K, uy = (a_y - 0.5f * h) / K;
					return a_d / std::sqrt(1.0f + ux * ux + uy * uy);
				};
				// closeness x depth is about constant: measure it at hands and feet, where the skin is right at the bone
				const float        sHead = head * viewZ(g_popDist, static_cast<float>(hx), static_cast<float>(hy));
				std::vector<float> ss;
				for (std::size_t i = 0; i < nb; ++i) {
					if (I(i, 8) < 0.5f || I(i, 4) != 10.0f) continue;
					const int bx = int(g_popPts[i].first * w), by = int(g_popPts[i].second * h);
					if (bx < 0 || by < 0 || bx >= w || by >= h) continue;
					const float c = g_popC[static_cast<std::size_t>(by) * w + bx];
					if (c <= 0.0f) continue;
					const float s = c * viewZ(I(i, 0), static_cast<float>(bx), static_cast<float>(by));
					if (s > sHead * 0.8f && s < sHead * 1.25f) ss.push_back(s);  // not hidden behind something
				}
				float S = sHead;
				if (ss.size() >= 4) {
					std::nth_element(ss.begin(), ss.begin() + ss.size() / 2, ss.end());
					S = ss[ss.size() / 2];
				}
				// height = a*X + b*Y + c*Z + e, with X, Y, Z the bone's place seen from the camera (least squares)
				double      A[4][5] = {};
				int         nfit = 0;
				float       minBone = 1e9f;
				const auto  feat = [&](float a_x, float a_y, float a_z, double* a_f) {
                    a_f[0] = (a_x - 0.5f * w) * a_z / K;
                    a_f[1] = (a_y - 0.5f * h) * a_z / K;
                    a_f[2] = a_z;
                    a_f[3] = 1.0;
				};
				for (std::size_t i = 0; i < nb; ++i) {
					if (I(i, 8) < 0.5f) continue;
					const float bx = g_popPts[i].first * w, by = g_popPts[i].second * h;
					double      f[4];
					feat(bx, by, viewZ(I(i, 0), bx, by), f);
					for (int r = 0; r < 4; ++r) {
						for (int c = 0; c < 4; ++c) A[r][c] += f[r] * f[c];
						A[r][4] += f[r] * I(i, 3);
					}
					minBone = (std::min)(minBone, I(i, 3));
					++nfit;
				}
				bool solved = nfit >= 12;
				for (int c = 0; c < 4 && solved; ++c) {  // Gauss-Jordan with pivoting
					int piv = c;
					for (int r = c + 1; r < 4; ++r)
						if (std::abs(A[r][c]) > std::abs(A[piv][c])) piv = r;
					if (std::abs(A[piv][c]) < 1e-9) { solved = false; break; }
					for (int k = 0; k < 5; ++k) std::swap(A[c][k], A[piv][k]);
					for (int r = 0; r < 4; ++r) {
						if (r == c) continue;
						const double m = A[r][c] / A[c][c];
						for (int k = c; k < 5; ++k) A[r][k] -= m * A[c][k];
					}
				}
				double co[4] = {};
				if (solved)
					for (int r = 0; r < 4; ++r) co[r] = A[r][4] / A[r][r];
				double err = 0.0;
				if (solved) {
					for (std::size_t i = 0; i < nb; ++i) {
						if (I(i, 8) < 0.5f) continue;
						const float bx = g_popPts[i].first * w, by = g_popPts[i].second * h;
						double      f[4];
						feat(bx, by, viewZ(I(i, 0), bx, by), f);
						const double e = co[0] * f[0] + co[1] * f[1] + co[2] * f[2] + co[3] - I(i, 3);
						err += e * e;
					}
					err = std::sqrt(err / nfit);
				}
				if (!solved || err > 4.0) {
					SKSE::log::info("Photo: ground not used (skeleton fit {}, error {:.1f})", solved ? "ok" : "failed", err);
				} else {
					// the ground is where she stands - but never above her lowest bone (a pose off the ground, a sunk position)
					// standing (or kneeling) - the feet are the lowest part: the floor is right under the toes.
					// Otherwise (lying, sitting, wings hanging lower) only below the ground she was placed on.
					float footMin = 1e9f, allMin = 1e9f;
					for (std::size_t i = 0; i < nb; ++i) {
						allMin = (std::min)(allMin, I(i, 3));
						if (I(i, 8) > 1.5f) footMin = (std::min)(footMin, I(i, 3));
					}
					const bool   onFeet = footMin < 1e8f && footMin <= allMin + 3.0f;
					const float  ground = onFeet ? footMin - 3.5f : (std::min)(g_popGround, minBone - 2.0f);
					const double cutZ = ground + 1.5;
					SKSE::log::info("Photo: placed at height {:.1f}, lowest toe {:.1f}, lowest bone {:.1f}{}", g_popGround,
						footMin < 1e8f ? footMin : 0.0f, allMin, onFeet ? " - standing" : "");
					std::size_t  low = 0;
					for (std::size_t k = 0; k < pass.size(); ++k) {
						if (!pass[k]) continue;
						const float c = g_popC[k];
						if (c <= 0.0f) continue;
						double f[4];
						feat(static_cast<float>(k % w), static_cast<float>(k / w), S / c, f);
						if (co[0] * f[0] + co[1] * f[1] + co[2] * f[2] + co[3] < cutZ) {
							pass[k] = 0;
							++low;
						}
					}
					SKSE::log::info("Photo: ground at {:.0f} (fit error {:.1f}, scale {:.3f}): {:.1f}% of the picture below it left out",
						ground, err, S / sHead, 100.0 * low / pass.size());
				}
			}
		}
		// ...but only what is connected on screen to the skeleton: walls or pillars beside the character stay out
		std::vector<std::uint8_t> mask(pass.size(), 0);
		std::vector<int>          stack;
		auto                      seed = [&](int x, int y) {
			if (x < 0 || y < 0 || x >= w || y >= h) return;
			const std::size_t k = static_cast<std::size_t>(y) * w + x;
			if (pass[k] && !mask[k]) { mask[k] = 1; stack.push_back(static_cast<int>(k)); }
		};
		const bool haveInfo = g_popPtD.size() == g_popPts.size() * 9;
		for (std::size_t si = 0; si < g_popPts.size(); ++si) {
			if (haveInfo && g_popPtD[si * 9 + 8] < 0.5f) continue;  // only body bones start the fill: wings and tails join
			                                                          // in through her, a stray helper node on the floor can't
			const auto [px, py] = g_popPts[si];
			const int cx = int(px * w), cy = int(py * h);
			for (int dy = -3; dy <= 3; ++dy)
				for (int dx = -3; dx <= 3; ++dx) seed(cx + dx, cy + dy);
		}
		seed(hx, hy);
		while (!stack.empty()) {
			const int k = stack.back();
			stack.pop_back();
			const int x = k % w, y = k / w;
			seed(x - 1, y); seed(x + 1, y); seed(x, y - 1); seed(x, y + 1);
		}
		// loose specks (a bit of grass or a particle that moved, picked up next to a bone) are not her: keep only
		// pieces of a real size - wings, tail and weapons are joined to her and stay
		{
			std::vector<int> lab(mask.size(), 0), sizes(1, 0), q;
			for (std::size_t s0 = 0; s0 < mask.size(); ++s0) {
				if (!mask[s0] || lab[s0]) continue;
				const int id = static_cast<int>(sizes.size());
				int       cnt = 0;
				q.assign(1, static_cast<int>(s0));
				lab[s0] = id;
				while (!q.empty()) {
					const int k = q.back();
					q.pop_back();
					++cnt;
					const int x = k % w, y = k / w;
					const int nb4[4] = { x > 0 ? k - 1 : -1, x < w - 1 ? k + 1 : -1, y > 0 ? k - w : -1, y < h - 1 ? k + w : -1 };
					for (int j : nb4)
						if (j >= 0 && mask[j] && !lab[j]) { lab[j] = id; q.push_back(j); }
				}
				sizes.push_back(cnt);
			}
			int big = 0;
			for (int v : sizes) big = (std::max)(big, v);
			const int minSize = (std::max)(w * h / 20000, big / 100);
			int pieces = 0;
			for (std::size_t i = 1; i < sizes.size(); ++i) pieces += sizes[i] < minSize ? 1 : 0;
			for (std::size_t k = 0; k < mask.size(); ++k)
				if (mask[k] && sizes[lab[k]] < minSize) mask[k] = 0;
			if (pieces) SKSE::log::info("Photo: {} loose specks left out", pieces);
		}
		std::size_t n = 0;
		for (auto v : mask) n += v;
		// letterbox (black bars from the ENB, or a black crop look) in the second shot: there the overlays are hidden,
		// so the bars would show only where the character is. Those rows are taken whole from one shot instead:
		// with a backdrop from the second (the bars run straight across), otherwise from the first (as on screen).
		const auto blackRow = [&](int y) {
			const std::uint8_t* r = &a_b.bgr[static_cast<std::size_t>(y) * w * 3];
			for (int x = 0; x < w; x += 2)
				if (r[x * 3] > 6 || r[x * 3 + 1] > 6 || r[x * 3 + 2] > 6) return false;
			return true;
		};
		int barT = 0, barB = 0;
		while (barT < h / 4 && blackRow(barT)) ++barT;
		while (barB < h / 4 && blackRow(h - 1 - barB)) ++barB;
		const bool bars = barT >= 2 && barB >= 2 && std::abs(barT - barB) <= (std::max)(barT, barB) / 2 + 2;  // both, about the same size
		if (bars) SKSE::log::info("Photo: letterbox found ({} / {} rows) - kept straight across", barT, barB);
		else barT = barB = 0;
		Img out = a;
		for (int y = 0; y < h; ++y) {
			if (y < barT || y >= h - barB) {
				if (g_popPreferB) std::memcpy(&out.bgr[static_cast<std::size_t>(y) * w * 3], &a_b.bgr[static_cast<std::size_t>(y) * w * 3], static_cast<std::size_t>(w) * 3);
				continue;
			}
			for (int x = 0; x < w; ++x) {
				int c = 0, t = 0;
				for (int yy = (std::max)(0, y - 1); yy <= (std::min)(h - 1, y + 1); ++yy)
					for (int xx = (std::max)(0, x - 1); xx <= (std::min)(w - 1, x + 1); ++xx, ++t) c += mask[static_cast<std::size_t>(yy) * w + xx];
				if (!c) continue;
				const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 3;
				for (int ch = 0; ch < 3; ++ch) out.bgr[i + ch] = static_cast<std::uint8_t>((a.bgr[i + ch] * (t - c) + a_b.bgr[i + ch] * c) / t);
			}
		}
		SKSE::log::info("Photo: character found ({:.1f}% of the picture)", 100.0 * n / mask.size());
		if (n > 0) PhotoFx(out, a, a_b, mask);
		a_b = std::move(out);
	}

	// the outermost row / column of a cut photo can hold the crop look's soft edge (seen where the character
	// comes in from the second shot): give them the colour of the pixel next to them
	void EdgeClean(Img& a_img, int x0, int y0, int x1, int y1)
	{
		if (x1 - x0 < 3 || y1 - y0 < 3) return;
		auto px = [&](int x, int y) { return &a_img.bgr[(static_cast<std::size_t>(y) * a_img.w + x) * 3]; };
		for (int x = x0; x < x1; ++x) {
			std::memcpy(px(x, y0), px(x, y0 + 1), 3);
			std::memcpy(px(x, y1 - 1), px(x, y1 - 2), 3);
		}
		for (int y = y0; y < y1; ++y) {
			std::memcpy(px(x0, y), px(x0 + 1, y), 3);
			std::memcpy(px(x1 - 1, y), px(x1 - 2, y), 3);
		}
	}

	// ---- read the back buffer (render thread), then crop + encode on a worker thread ----
	void Capture(IDXGISwapChain* a_sc)
	{
		ID3D11Texture2D* back = nullptr;
		if (FAILED(a_sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) || !back) {
			SKSE::log::warn("Photo: no back buffer");
			return;
		}
		ID3D11Device* dev = nullptr;
		back->GetDevice(&dev);
		ID3D11DeviceContext* ctx = nullptr;
		dev->GetImmediateContext(&ctx);
		D3D11_TEXTURE2D_DESC d{};
		back->GetDesc(&d);

		ID3D11Texture2D* src = back;
		ID3D11Texture2D* resolved = nullptr;
		if (d.SampleDesc.Count > 1) {  // multisampled: resolve first
			D3D11_TEXTURE2D_DESC r = d;
			r.SampleDesc = { 1, 0 };
			r.BindFlags = 0;
			r.MiscFlags = 0;
			if (SUCCEEDED(dev->CreateTexture2D(&r, nullptr, &resolved))) {
				ctx->ResolveSubresource(resolved, 0, back, 0, d.Format);
				src = resolved;
			}
		}
		D3D11_TEXTURE2D_DESC s = d;
		s.SampleDesc = { 1, 0 };
		s.Usage = D3D11_USAGE_STAGING;
		s.BindFlags = 0;
		s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		s.MiscFlags = 0;
		s.MipLevels = 1;
		s.ArraySize = 1;
		ID3D11Texture2D* stage = nullptr;
		Img              img{ static_cast<int>(d.Width), static_cast<int>(d.Height), {} };
		bool             ok = false;
		if (SUCCEEDED(dev->CreateTexture2D(&s, nullptr, &stage))) {
			ctx->CopyResource(stage, src);
			D3D11_MAPPED_SUBRESOURCE map{};
			if (SUCCEEDED(ctx->Map(stage, 0, D3D11_MAP_READ, 0, &map))) {
				img.bgr.resize(static_cast<std::size_t>(img.w) * img.h * 3);
				const DXGI_FORMAT f = d.Format;
				const bool rgba8 = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_TYPELESS;
				const bool bgra8 = f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
				                   f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
				const bool rgb10 = f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R10G10B10A2_TYPELESS;
				if (rgba8 || bgra8 || rgb10) {
					for (int y = 0; y < img.h; ++y) {
						const auto*   row = static_cast<const std::uint8_t*>(map.pData) + static_cast<std::size_t>(y) * map.RowPitch;
						std::uint8_t* out = &img.bgr[static_cast<std::size_t>(y) * img.w * 3];
						for (int x = 0; x < img.w; ++x, out += 3) {
							const std::uint8_t* p = row + x * 4;
							if (rgba8) { out[0] = p[2]; out[1] = p[1]; out[2] = p[0]; }
							else if (bgra8) { out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; }
							else {
								std::uint32_t v;
								std::memcpy(&v, p, 4);
								out[2] = static_cast<std::uint8_t>(((v >> 0) & 1023) >> 2);
								out[1] = static_cast<std::uint8_t>(((v >> 10) & 1023) >> 2);
								out[0] = static_cast<std::uint8_t>(((v >> 20) & 1023) >> 2);
							}
						}
					}
					ok = true;
				} else {
					SKSE::log::warn("Photo: unsupported back buffer format {}", static_cast<int>(f));
				}
				ctx->Unmap(stage, 0);
			}
			stage->Release();
		}
		std::vector<float> depth;
		if (ok && g_popStage == 1) {
			g_depthRev = -1;
			depth = ReadDepth(dev, ctx, img.w, img.h);
		}
		if (g_popStage == 4) {  // the extra frame with the character hidden: only its depth is used
			if (ok) g_popCul = ReadDepth(dev, ctx, img.w, img.h);
			ShowMeshes();  // always show her again
			g_popObj = nullptr;
		}
		if (resolved) resolved->Release();
		ctx->Release();
		dev->Release();
		back->Release();
		if (!ok) {
			g_popStage = 0;
			g_popB = {};
			return;
		}
		if (g_popStage == 1) {  // shot A: keep it, the menu now hides the frames and asks for shot B
			g_popA = std::move(img);
			g_popC = std::move(depth);
			g_popWait = 0;
			g_popStage = 2;
			return;
		}
		if (g_popStage == 3 && g_popObj && !g_popC.empty()) {  // shot B: keep it, hide her and wait for one more frame
			g_popB = std::move(img);
			g_popHidden.clear();
			HideMeshes(g_popObj.get());
			SKSE::log::info("Photo: {} meshes of the character hidden for one frame", g_popHidden.size());
			g_popStage = 4;
			g_delay = 2;
			g_pending = true;
			return;
		}
		if (g_popStage == 4) {
			img = std::move(g_popB);
			g_popB = {};
			g_popStage = 3;
		}
		if (g_popStage == 3) {
			PopComposite(img);
			g_popCul.clear();
			g_popStage = 0;
			g_popA = {};
			g_popC.clear();
		}

		std::wstring path;
		bool         crop;
		float        rect[4];
		{
			std::lock_guard l(g_lock);
			path = g_path;
			crop = g_crop;
			std::copy(std::begin(g_rect), std::end(g_rect), rect);
		}
		const int mode = g_copyMode;
		std::vector<std::uint8_t> stk;
		const int                 sw = g_stkW, sh = g_stkH;
		stk.swap(g_stk);
		g_stkW = g_stkH = 0;
		std::thread([img = std::move(img), path, crop, mode, r0 = rect[0], r1 = rect[1], r2 = rect[2], r3 = rect[3], stk = std::move(stk), sw, sh]() mutable {
			if (!stk.empty()) {
				std::wstring sp = path.size() > 4 ? path.substr(0, path.size() - 4) : path;
				if (WritePngBGRA(sp + L" (sticker).png", stk, sw, sh)) SKSE::log::info("Photo sticker saved ({}x{})", sw, sh);
				else SKSE::log::warn("Photo: could not write the sticker");
			}
			int x0 = 0, y0 = 0, x1 = img.w, y1 = img.h;
			if (r0 >= 0.0f) {  // the crop look's window, measured by the menu: frames inside it stay whole
				x0 = std::clamp(static_cast<int>(std::ceil(r0 * img.w)), 0, img.w - 1);
				y0 = std::clamp(static_cast<int>(std::ceil(r1 * img.h)), 0, img.h - 1);
				x1 = std::clamp(static_cast<int>(std::floor(r2 * img.w)), x0 + 1, img.w);
				y1 = std::clamp(static_cast<int>(std::floor(r3 * img.h)), y0 + 1, img.h);
				crop = true;
				EdgeClean(img, x0, y0, x1, y1);
			} else if (crop) TrimMattes(img, x0, y0, x1, y1);
			const bool ok = WritePng(path, img, x0, y0, x1, y1);
			if (ok) SKSE::log::info("Photo saved ({}x{}{})", x1 - x0, y1 - y0, crop ? ", cropped" : "");
			else SKSE::log::warn("Photo: could not write the PNG");
			if (ok && mode > 0) WriteCopy(path, img, x0, y0, x1, y1, mode);
		}).detach();
	}

	HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* a_sc, UINT a_sync, UINT a_flags)
	{
		if (g_pending || g_popStage != 0) CursorVisible(false);  // SAM can bring the cursor back while we wait
		if (g_pending && --g_delay <= 0) {
			g_pending = false;
			Capture(a_sc);
			if (g_popStage != 2 && g_popStage != 4) CursorVisible(true);
		} else if (g_popStage == 2 && ++g_popWait > 120) {  // the menu never asked for shot B: save shot A as it is
			SKSE::log::warn("Photo: Pop-out Frame timed out, saving the normal photo");
			g_popC.clear();  // no depth: the composite keeps shot A
			g_popStage = 3;
			g_delay = 1;
			g_pending = true;
		}
		return g_origPresent(a_sc, a_sync, a_flags);
	}

	std::filesystem::path Folder()
	{
		auto dir = SKSE::log::log_directory();  // ...\My Games\Skyrim Special Edition\SKSE
		std::filesystem::path base = dir ? dir->parent_path() : std::filesystem::path("Data\\SAM");
		return base / "Screen Archery";
	}
}

namespace Photo
{
	void Install()
	{
		if (g_hooked) return;
		LoadIni();
		SKSE::log::info("Photo: hotkey {}", KeyName());
		auto* r = RE::BSGraphics::Renderer::GetSingleton();
		auto* sc = r ? static_cast<IDXGISwapChain*>(SwapChainOf(r)) : nullptr;
		if (!sc) {
			SKSE::log::warn("Photo: swap chain not found - Take Photo disabled");
			return;
		}
		void** vt = *reinterpret_cast<void***>(sc);
		DWORD  old = 0;
		if (!VirtualProtect(&vt[8], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return;
		g_origPresent = reinterpret_cast<PresentFn>(vt[8]);
		vt[8] = reinterpret_cast<void*>(&HookedPresent);
		VirtualProtect(&vt[8], sizeof(void*), old, &old);
		g_hooked = true;
		SKSE::log::info("Photo: ready, photos go to {} (extra copy mode {})", Folder().string(), g_copyMode.load());
	}

	std::string Take(bool a_crop, const std::string& a_character, const std::string& a_place, const float* a_rect)
	{
		if (!g_hooked) {
			g_popStage = 0;  // no photo is coming: don't leave a two-shot photo waiting
			return {};
		}
		std::error_code ec;
		const auto      dir = Folder();
		std::filesystem::create_directories(dir, ec);
		const std::time_t t = std::time(nullptr);
		std::tm           tm{};
		localtime_s(&tm, &t);
		wchar_t stamp[64];
		wcsftime(stamp, 64, L"%Y-%m-%d %H-%M-%S", &tm);
		std::wstring base;
		for (const std::string& part : { a_character, a_place }) {
			const std::wstring w = Clean(Wide(part));
			if (!w.empty()) base += w + L" - ";
		}
		base = base.empty() ? std::wstring(L"SAM ") + stamp : base + stamp;
		std::wstring file = base + L".png";
		for (int i = 2; std::filesystem::exists(dir / file, ec); ++i) file = base + L" (" + std::to_wstring(i) + L").png";
		{
			std::lock_guard l(g_lock);
			g_path = (dir / file).wstring();
			g_crop = a_crop;
			for (int i = 0; i < 4; ++i) g_rect[i] = a_rect ? a_rect[i] : -1.0f;
		}
		CursorVisible(false);
		g_delay = 3;
		g_pending = true;
		return Narrow(file);
	}

	void SetPop(float a_x, float a_y, float a_dist, float a_far, std::vector<std::pair<float, float>> a_pts, bool a_preferB,
		std::vector<float> a_ptDist)
	{
		g_popPtD = std::move(a_ptDist);
		g_popPreferB = a_preferB;
		g_popX = a_x;
		g_popY = a_y;
		g_popDist = a_dist;
		g_popFar = a_far;
		g_popPts = std::move(a_pts);
		g_popGroundOk = false;
		g_popObj = nullptr;
		g_popCul.clear();
		g_popStage = 1;
	}
	void SetPhotoFx(const int* v, int n)
	{
		const auto at = [&](int i, int d) { return i < n ? v[i] : d; };
		g_fxBg = std::clamp(at(0, 0), 0, 5);
		g_fxOl = std::clamp(at(1, 0), 0, 3);
		g_fxOc = std::clamp(at(2, 0), 0, 9);
		g_fxOz = std::clamp(at(3, 4), 1, 10);
		g_fxStk = at(4, 0) != 0;
		g_fxRim = std::clamp(at(5, 0), 0, 4);
		g_fxRimC = std::clamp(at(6, 0), 0, 9);
		g_fxRimW = std::clamp(at(7, 3), 1, 10);
		g_fxSpl = std::clamp(at(8, 0), 0, 8);
		g_fxDe = std::clamp(at(9, 0), 0, 2);
		g_fxRef = std::clamp(at(10, 0), 0, 3);
	}
	void SetPopActor(void* a_3d) { g_popObj = RE::NiPointer<RE::NiAVObject>(static_cast<RE::NiAVObject*>(a_3d)); }
	void SetPopGround(float a_z)
	{
		g_popGround = a_z;
		g_popGroundOk = true;
	}
	int  PopStage() { return g_popStage; }
	void PopShotB()
	{
		if (g_popStage != 2) return;
		g_popStage = 3;
		g_delay = 2;
		g_pending = true;
	}
	void SetPopDepth(int a_units) { g_popDepth = std::clamp(a_units, 10, 400); }

	void SetCopyMode(int a_mode)
	{
		g_copyMode = std::clamp(a_mode, 0, 2);
		SaveIni();
		SKSE::log::info("Photo: extra copy mode {}", g_copyMode.load());
	}
	int CopyMode() { return g_copyMode; }

	int  HotKey() { return g_key; }
	int  HotMods() { return g_mods; }
	void SetHotKey(int a_key, int a_mods)
	{
		g_key = a_key;
		g_mods = a_mods & 7;
		SaveIni();
		SKSE::log::info("Photo: hotkey set to {}", KeyName());
	}
	std::string KeyName()
	{
		static const char* names[256] = {};
		static bool        init = false;
		if (!init) {
			init = true;
			const char* row1 = "1234567890";
			for (int i = 0; i < 10; ++i) {
				static char b[10][2];
				b[i][0] = row1[i];
				names[0x02 + i] = b[i];
			}
			const std::pair<int, const char*> fixed[] = {
				{ 0x01, "Esc" }, { 0x0C, "-" }, { 0x0D, "=" }, { 0x0E, "Backspace" }, { 0x0F, "Tab" },
				{ 0x10, "Q" }, { 0x11, "W" }, { 0x12, "E" }, { 0x13, "R" }, { 0x14, "T" }, { 0x15, "Y" }, { 0x16, "U" },
				{ 0x17, "I" }, { 0x18, "O" }, { 0x19, "P" }, { 0x1A, "[" }, { 0x1B, "]" }, { 0x1C, "Enter" },
				{ 0x1E, "A" }, { 0x1F, "S" }, { 0x20, "D" }, { 0x21, "F" }, { 0x22, "G" }, { 0x23, "H" }, { 0x24, "J" },
				{ 0x25, "K" }, { 0x26, "L" }, { 0x27, ";" }, { 0x28, "'" }, { 0x29, "`" }, { 0x2B, "\\" },
				{ 0x2C, "Z" }, { 0x2D, "X" }, { 0x2E, "C" }, { 0x2F, "V" }, { 0x30, "B" }, { 0x31, "N" }, { 0x32, "M" },
				{ 0x33, "," }, { 0x34, "." }, { 0x35, "/" }, { 0x37, "Num *" }, { 0x39, "Space" },
				{ 0x3B, "F1" }, { 0x3C, "F2" }, { 0x3D, "F3" }, { 0x3E, "F4" }, { 0x3F, "F5" }, { 0x40, "F6" },
				{ 0x41, "F7" }, { 0x42, "F8" }, { 0x43, "F9" }, { 0x44, "F10" }, { 0x57, "F11" }, { 0x58, "F12" },
				{ 0x47, "Num 7" }, { 0x48, "Num 8" }, { 0x49, "Num 9" }, { 0x4A, "Num -" }, { 0x4B, "Num 4" },
				{ 0x4C, "Num 5" }, { 0x4D, "Num 6" }, { 0x4E, "Num +" }, { 0x4F, "Num 1" }, { 0x50, "Num 2" },
				{ 0x51, "Num 3" }, { 0x52, "Num 0" }, { 0x53, "Num ." }, { 0x9C, "Num Enter" }, { 0xB5, "Num /" },
				{ 0xB7, "Print Screen" }, { 0xC5, "Pause" }, { 0xC7, "Home" }, { 0xC8, "Up" }, { 0xC9, "Page Up" },
				{ 0xCB, "Left" }, { 0xCD, "Right" }, { 0xCF, "End" }, { 0xD0, "Down" }, { 0xD1, "Page Down" },
				{ 0xD2, "Insert" }, { 0xD3, "Delete" }
			};
			for (auto& [k, n] : fixed) names[k] = n;
		}
		std::string out;
		const int   m = g_mods;
		if (m & 2) out += "Ctrl+";
		if (m & 4) out += "Alt+";
		if (m & 1) out += "Shift+";
		const int k = g_key;
		out += (k > 0 && k < 256 && names[k]) ? std::string(names[k]) : std::format("Key {}", k);
		return out;
	}
}
