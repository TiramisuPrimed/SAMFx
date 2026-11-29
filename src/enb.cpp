// SAMFx - colour grading under ENB.
// ENB replaces the game's colour processing with its own shader (enbeffect.fx), so the vanilla image space
// settings do nothing there. ENB has a small SDK (functions exported from its d3d11.dll) that lets plugins read
// and change the preset's parameters while the game runs. We find the preset's own saturation / contrast /
// brightness parameters in enbseries\enbeffect.fx.ini and scale them, and put the originals back on reset.
// Changes are never written to the preset files (unless the user presses Save in ENB's own menu).
#include <SKSE/SKSE.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "enb.h"

namespace
{
	// ---- ENB SDK (version 1000+) ----
	enum ENBParameterType : unsigned long
	{
		ENBParam_NONE = 0,
		ENBParam_FLOAT = 1,
		ENBParam_INT = 2,
		ENBParam_HEX = 3,
		ENBParam_BOOL = 4,
		ENBParam_COLOR3 = 5,
		ENBParam_COLOR4 = 6,
		ENBParam_VECTOR3 = 7,
		ENBParam_FORCEDWORD = 0x7fffffff
	};
	struct ENBParameter
	{
		unsigned char    Data[16];
		unsigned long    Size;
		ENBParameterType Type;
	};
	using GetSDKVersionFn = long (*)();
	using GetParamFn = BOOL (*)(char*, char*, char*, ENBParameter*);
	using SetParamFn = BOOL (*)(char*, char*, char*, ENBParameter*);
	enum ENBCallbackType : unsigned long { ENBCallback_EndFrame = 1, ENBCallback_BeginFrame = 2 };
	using CallbackFn = void(WINAPI*)(ENBCallbackType);
	using SetCallbackFn = void (*)(CallbackFn);

	GetParamFn g_get = nullptr;
	SetParamFn g_set = nullptr;
	bool       g_tried = false;

	enum class Kind { Saturation, Contrast, Brightness };
	struct Param
	{
		std::string file;      // "enbeffect.fx"
		std::string category;  // which category spelling ENB accepted ("" = null)
		bool        nullCat;
		std::string key;       // UI name, e.g. "Saturation Day"
		Kind        kind;
		float       original;
	};
	std::vector<Param> g_params;
	bool               g_changed = false;
	bool               g_discovered = false;

	std::string Lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	}
	std::string Trim(std::string s)
	{
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
		std::size_t i = 0;
		while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
		return s.substr(i);
	}

	void WINAPI OnEnbFrame(ENBCallbackType a_type);
	void        SwapParams(std::vector<Param>&& a_list);
	bool        HasPending();

	bool Load()
	{
		if (g_tried) return g_get && g_set;
		g_tried = true;
		for (const char* dll : { "d3d11.dll", "enbseries.dll", "d3d11_enb.dll" }) {
			HMODULE m = GetModuleHandleA(dll);
			if (!m) continue;
			auto ver = reinterpret_cast<GetSDKVersionFn>(GetProcAddress(m, "ENBGetSDKVersion"));
			auto get = reinterpret_cast<GetParamFn>(GetProcAddress(m, "ENBGetParameter"));
			auto set = reinterpret_cast<SetParamFn>(GetProcAddress(m, "ENBSetParameter"));
			auto cb = reinterpret_cast<SetCallbackFn>(GetProcAddress(m, "ENBSetCallbackFunction"));
			if (ver && get && set && cb) {
				g_get = get;
				g_set = set;
				cb(&OnEnbFrame);  // ENB only accepts parameter changes from inside its own frame callback
				SKSE::log::info("ENB found in {} (SDK {})", dll, ver());
				return true;
			}
		}
		SKSE::log::info("ENB not found - colour grading uses the game's image space only");
		return false;
	}

	const char* kFiles[] = { nullptr, "enbeffect.fx" };  // file null + category [ENBEFFECT.FX] is what ENB accepts
	int         g_diag = 0;  // how many keys get a full diagnostic dump

	bool GetFloat(const char* a_file, const std::string& a_cat, bool a_nullCat, const std::string& a_key, float& a_out)
	{
		ENBParameter p{};
		std::string  f = a_file ? a_file : "", c = a_cat, k = a_key;
		BOOL r = g_get(a_file ? f.data() : nullptr, a_nullCat ? nullptr : c.data(), k.data(), &p);
		if (g_diag > 0)
			SKSE::log::info("ENB diag: file '{}' cat {} key '{}' -> ok {} type {} size {}",
				a_file ? a_file : "(null)", a_nullCat ? std::string("(null)") : "'" + c + "'", a_key, r ? 1 : 0,
				static_cast<unsigned long>(p.Type), p.Size);
		if (!r || p.Size < 4) return false;
		if (p.Type == ENBParam_FLOAT) { std::memcpy(&a_out, p.Data, 4); return true; }
		return false;
	}
	bool SetFloat(const Param& a_p, float a_v)
	{
		ENBParameter p{};
		std::memcpy(p.Data, &a_v, 4);
		p.Size = 4;
		p.Type = ENBParam_FLOAT;
		std::string f = a_p.file, c = a_p.category, k = a_p.key;
		return g_set(f.data(), c.empty() ? nullptr : c.data(), k.data(), &p) != FALSE;
	}

	// Reads enbseries\enbeffect.fx.ini and asks ENB for every saturation / contrast / brightness key in it.
	void Discover()
	{
		std::vector<Param> list;
		g_diag = 0;
		std::ifstream in("enbseries\\enbeffect.fx.ini");
		if (!in) {
			SKSE::log::warn("ENB: enbseries\\enbeffect.fx.ini not found");
			return;
		}
		std::string line, section;
		int         found = 0, rejected = 0;
		while (std::getline(in, line)) {
			line = Trim(line);
			if (line.empty() || line[0] == ';' || line[0] == '#') continue;
			if (line.front() == '[') {
				section = line.substr(1, line.find(']') - 1);
				continue;
			}
			auto eq = line.find('=');
			if (eq == std::string::npos) continue;
			std::string key = Trim(line.substr(0, eq));
			if (g_diag > 0) SKSE::log::info("ENB diag: ini [{}] line '{}'", section, line);
			std::string lk = Lower(key);
			Kind        kind;
			if (lk.find("desat") != std::string::npos) continue;  // inverted meaning, leave alone
			if (lk.find("saturation") != std::string::npos) kind = Kind::Saturation;
			else if (lk.find("contrast") != std::string::npos) kind = Kind::Contrast;
			else if (lk.find("brightness") != std::string::npos) kind = Kind::Brightness;
			else continue;
			// ENB's docs are thin on how shader parameters are addressed, so try the likely spellings
			float v = 0.0f;
			bool  ok = false;
			for (const char* file : kFiles) {
				for (int ci = 0; ci < 4 && !ok; ++ci) {
					std::string cat = ci == 0 ? section : ci == 1 ? std::string("ENBEFFECT.FX") : std::string();
					bool        nullCat = ci == 3;
					if (GetFloat(file, cat, nullCat, key, v)) {
						list.push_back({ file ? file : "", cat, nullCat, key, kind, v });
						SKSE::log::info("ENB: [{}] {} = {:.3f} (file '{}', category '{}')", section, key, v, file ? file : "(null)", nullCat ? "(null)" : cat);
						ok = true;
						++found;
					}
				}
				if (ok) break;
			}
			if (g_diag > 0) --g_diag;
			if (!ok) ++rejected;
		}
		SKSE::log::info("ENB: {} colour parameters usable, {} not readable", found, rejected);
		SwapParams(std::move(list));
	}

	float Scaled(const Param& a_p, float a_factor)
	{
		// parameters around 1 are multipliers; parameters around 0 are offsets
		if (std::fabs(a_p.original) < 0.05f) return a_p.original + (a_factor - 1.0f);
		return a_p.original * a_factor;
	}
}

namespace
{
	// values waiting for ENB's next frame callback
	std::mutex         g_lock;
	bool               g_pending = false;
	std::vector<float> g_pendingValues;

	void SwapParams(std::vector<Param>&& a_list)
	{
		std::lock_guard l(g_lock);
		g_params = std::move(a_list);
	}
	bool HasPending()
	{
		std::lock_guard l(g_lock);
		return g_pending;
	}

	void Queue(std::vector<float> a_values)
	{
		std::lock_guard l(g_lock);
		g_pendingValues = std::move(a_values);
		g_pending = true;
	}

	// ---- depth of field (Kitsuune "Advanced Depth of Field" style presets) ----
	const char* kDofCat = "ENBDEPTHOFFIELD.FX";
	const char* kFocusType = "|- Focus Type (1-Auto, 2-Mouse, 3-Manual)";
	const char* kFocusDepth = "|- Manual Focus Depth";
	const char* kMaxSize = "|- Bokeh - Shape Max Size";
	const char* kFarCurve = "|- DOF - Far Blur Curve";
	const char* kAfX = "|- Autofocus Sample CenterX";
	const char* kAfY = "|- Autofocus Sample CenterY";
	const char* kAfR = "|- Autofocus Sample Radius";
	struct RawSet
	{
		std::string  key;
		ENBParameter val;
		std::string  cat = kDofCat;  // shader category, or an enbseries.ini section
	};
	const char* kEffectCat = "EFFECT";
	const char* kEnableDof = "EnableDepthOfField";
	std::vector<RawSet> g_dofOrig;       // preset values to put back
	std::vector<RawSet> g_dofPending;    // waiting for the frame callback
	bool                g_dofChanged = false;

	bool GetRaw(const char* a_key, ENBParameter& a_out, const char* a_cat = nullptr)
	{
		std::string c = a_cat ? a_cat : kDofCat, k = a_key;
		a_out = {};
		return g_get(nullptr, c.data(), k.data(), &a_out) != FALSE;
	}
	bool SetRaw(const RawSet& a_s)
	{
		std::string  c = a_s.cat, k = a_s.key;
		ENBParameter v = a_s.val;
		return g_set(nullptr, c.data(), k.data(), &v) != FALSE;
	}
	ENBParameter Like(const ENBParameter& a_orig, float a_v)  // same type as the preset's parameter
	{
		ENBParameter p = a_orig;
		if (p.Type == ENBParam_INT || p.Type == ENBParam_HEX) {
			int i = static_cast<int>(a_v + 0.5f);
			std::memcpy(p.Data, &i, 4);
		} else {
			p.Type = ENBParam_FLOAT;
			p.Size = 4;
			std::memcpy(p.Data, &a_v, 4);
		}
		return p;
	}
	float AsFloat(const ENBParameter& a_p)
	{
		if (a_p.Type == ENBParam_INT || a_p.Type == ENBParam_HEX) { int i; std::memcpy(&i, a_p.Data, 4); return static_cast<float>(i); }
		float f;
		std::memcpy(&f, a_p.Data, 4);
		return f;
	}

	void WINAPI OnEnbFrame(ENBCallbackType a_type)
	{
		if (a_type != ENBCallback_BeginFrame) return;
		std::lock_guard l(g_lock);
		if (!g_dofPending.empty()) {
			int ok = 0;
			for (auto& s : g_dofPending)
				if (SetRaw(s)) ++ok;
			static int lastDof = -1;
			if (ok != lastDof) SKSE::log::info("ENB: depth of field set {}/{} parameters", ok, g_dofPending.size());
			lastDof = ok;
			g_dofPending.clear();
		}
		if (!g_pending) return;
		std::vector<float> values = std::move(g_pendingValues);
		g_pending = false;
		int ok = 0;
		for (std::size_t i = 0; i < values.size() && i < g_params.size(); ++i)
			if (SetFloat(g_params[i], values[i])) ++ok;
		static int lastOk = -1;
		if (ok != lastOk) SKSE::log::info("ENB: frame callback set {}/{} parameters", ok, values.size());
		lastOk = ok;
	}
}

namespace Enb
{
	bool Apply(float a_saturation, float a_brightness, float a_contrast)
	{
		if (!Load()) return false;
		// fresh originals each time a grade starts (not while a restore is still waiting for ENB)
		if (!g_changed && !g_discovered && !HasPending()) Discover();
		g_discovered = true;
		if (g_params.empty()) return false;
		std::vector<float> values;
		for (auto& p : g_params) {
			float f = p.kind == Kind::Saturation ? a_saturation : p.kind == Kind::Contrast ? a_contrast : a_brightness;
			values.push_back(Scaled(p, f));
		}
		Queue(std::move(values));
		g_changed = true;
		return true;
	}

	bool ApplyDof(float a_strength, float a_distance, float a_range, float a_fx, float a_fy)
	{
		if (!Load()) return false;
		std::lock_guard l(g_lock);
		if (!g_dofChanged) {  // remember the preset's own values first
			g_dofOrig.clear();
			for (const char* k : { kFocusType, kFocusDepth, kMaxSize, kFarCurve, kAfX, kAfY, kAfR }) {
				ENBParameter p;
				if (GetRaw(k, p)) g_dofOrig.push_back({ k, p });
				else SKSE::log::warn("ENB: depth of field parameter not found: {}", k);
			}
			if (g_dofOrig.empty()) return false;
			ENBParameter en;  // ENB's own "EnableDepthOfField" switch in enbseries.ini
			if (GetRaw(kEnableDof, en, kEffectCat)) {
				g_dofOrig.push_back({ kEnableDof, en, kEffectCat });
				SKSE::log::info("ENB: EnableDepthOfField is {}", (en.Data[0] != 0) ? "on" : "off");
			} else SKSE::log::warn("ENB: EnableDepthOfField not readable");
			for (auto& o : g_dofOrig) SKSE::log::info("ENB: preset {} = {:.3f} (type {})", o.key, AsFloat(o.val), static_cast<unsigned long>(o.val.Type));
		}
		g_dofPending.clear();
		for (auto& o : g_dofOrig) {
			if (o.key == kEnableDof) {
				ENBParameter on = o.val;
				std::memset(on.Data, 0, sizeof(on.Data));
				on.Data[0] = 1;
				g_dofPending.push_back({ o.key, on, o.cat });
				continue;
			}
			float v = AsFloat(o.val);
			const bool af = a_fx >= 0.0f && a_fy >= 0.0f;  // autofocus on the character's head
			if (o.key == kFocusType) v = af ? 1.0f : 3.0f;
			else if (o.key == kAfX) { if (af) v = a_fx; }
			else if (o.key == kAfY) { if (af) v = a_fy; }
			else if (o.key == kAfR) { if (af) v = 0.02f; }
			else if (o.key == kFocusDepth) v = std::clamp(a_distance / 10000.0f, 0.001f, 1.0f);
			else if (o.key == kMaxSize) v = v * (a_strength / 0.6f);                     // 60 = preset's own blur
			else if (o.key == kFarCurve) v = v * std::clamp(600.0f / (std::max)(a_range, 50.0f), 0.25f, 4.0f);
			g_dofPending.push_back({ o.key, Like(o.val, v), o.cat });
		}
		g_dofChanged = true;
		return true;
	}

	void RestoreDof()
	{
		if (!g_dofChanged || !Load()) return;
		std::lock_guard l(g_lock);
		g_dofPending = g_dofOrig;
		g_dofChanged = false;
		SKSE::log::info("ENB: depth of field restored");
	}

	void Restore()
	{
		g_discovered = false;
		if (!g_changed || !Load()) return;
		std::vector<float> values;
		for (auto& p : g_params) values.push_back(p.original);
		Queue(std::move(values));
		g_changed = false;
		SKSE::log::info("ENB: preset colours restored");
	}
}
