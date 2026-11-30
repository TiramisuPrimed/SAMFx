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
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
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

	using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
	PresentFn         g_origPresent = nullptr;
	bool              g_hooked = false;
	std::atomic<bool> g_pending{ false };
	std::atomic<int>  g_delay{ 0 };  // frames to wait (cursor hidden first)

	void CursorVisible(bool a_on)
	{
		SKSE::GetTaskInterface()->AddUITask([a_on] {
			auto* ui = RE::UI::GetSingleton();
			if (!ui) return;
			auto menu = ui->GetMenu(RE::BSFixedString("Cursor Menu"));
			if (menu && menu->uiMovie) menu->uiMovie->SetVisible(a_on);
		});
	}
	bool              g_crop = false;
	std::wstring      g_path;
	std::atomic<int>  g_copyMode{ 0 };  // 0 off, 1 Full HD, 2 4:5 social
	const wchar_t*    kIni = L"Data\\SAM\\SAMFx.ini";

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
		const Img small = Resized(m, x0, y0, x1, y1, tw, th);
		if (WritePng(p + suffix, small, 0, 0, tw, th)) SKSE::log::info("Photo copy saved ({}x{})", tw, th);
		else SKSE::log::warn("Photo: could not write the copy");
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
		if (resolved) resolved->Release();
		ctx->Release();
		dev->Release();
		back->Release();
		if (!ok) return;

		std::wstring path;
		bool         crop;
		{
			std::lock_guard l(g_lock);
			path = g_path;
			crop = g_crop;
		}
		const int mode = g_copyMode;
		std::thread([img = std::move(img), path, crop, mode]() {
			int x0 = 0, y0 = 0, x1 = img.w, y1 = img.h;
			if (crop) TrimMattes(img, x0, y0, x1, y1);
			const bool ok = WritePng(path, img, x0, y0, x1, y1);
			if (ok) SKSE::log::info("Photo saved ({}x{}{})", x1 - x0, y1 - y0, crop ? ", cropped" : "");
			else SKSE::log::warn("Photo: could not write the PNG");
			if (ok && mode > 0) WriteCopy(path, img, x0, y0, x1, y1, mode);
		}).detach();
	}

	HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* a_sc, UINT a_sync, UINT a_flags)
	{
		if (g_pending && --g_delay <= 0) {
			g_pending = false;
			Capture(a_sc);
			CursorVisible(true);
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
		std::wifstream f(kIni);
		std::wstring   line;
		while (std::getline(f, line))
			if (line.rfind(L"PhotoCopy=", 0) == 0 && line.size() > 10) g_copyMode = std::clamp(line[10] - L'0', 0, 2);
		SKSE::log::info("Photo: ready, photos go to {} (extra copy mode {})", Folder().string(), g_copyMode.load());
	}

	std::string Take(bool a_crop, const std::string& a_character, const std::string& a_place)
	{
		if (!g_hooked) return {};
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
		}
		CursorVisible(false);
		g_delay = 3;
		g_pending = true;
		return Narrow(file);
	}

	void SetCopyMode(int a_mode)
	{
		g_copyMode = std::clamp(a_mode, 0, 2);
		std::error_code ec;
		std::filesystem::create_directories(std::filesystem::path(kIni).parent_path(), ec);
		std::wofstream f(kIni, std::ios::trunc);
		f << L"PhotoCopy=" << g_copyMode.load() << L"\n";
		SKSE::log::info("Photo: extra copy mode {}", g_copyMode.load());
	}
	int CopyMode() { return g_copyMode; }
}
