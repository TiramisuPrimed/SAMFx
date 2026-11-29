// SAMFx - lets the Screen Archery add-on put effect shaders / visual effects on a character.
// Exposes _global.skse.plugins.SAMFx.* to every Scaleform menu (including Screen Archer Menu).
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include <spdlog/sinks/basic_file_sink.h>

namespace
{
	struct Entry
	{
		std::string   edid;
		RE::FormID    id{ 0 };
	};

	std::vector<Entry> g_shaders;  // EFSH
	std::vector<Entry> g_vfx;      // RFCT
	std::once_flag     g_scanned;

	std::string Lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	}

	// ---------- read editor IDs of EFSH / RFCT records straight from the plugin files ----------
	template <class T>
	bool ReadT(std::ifstream& f, T& v) { return static_cast<bool>(f.read(reinterpret_cast<char*>(&v), sizeof(T))); }

	void ScanFile(RE::TESFile* a_file)
	{
		std::string path = std::string("Data\\") + a_file->fileName;
		std::ifstream f(path, std::ios::binary);
		if (!f) return;
		f.seekg(0, std::ios::end);
		const std::int64_t size = f.tellg();
		f.seekg(0);

		char          type[4];
		std::uint32_t dataSize = 0, flags = 0, formID = 0;
		// TES4 header record
		if (!f.read(type, 4) || std::string(type, 4) != "TES4") return;
		ReadT(f, dataSize); ReadT(f, flags); ReadT(f, formID);
		f.seekg(8, std::ios::cur);
		std::int64_t  hdrEnd = static_cast<std::int64_t>(f.tellg()) + dataSize;
		std::uint32_t masters = 0;
		while (f.tellg() < hdrEnd) {
			char          st[4];
			std::uint16_t ss = 0;
			if (!f.read(st, 4) || !ReadT(f, ss)) return;
			if (std::string(st, 4) == "MAST") ++masters;
			f.seekg(ss, std::ios::cur);
		}
		f.seekg(hdrEnd);

		auto* dh = RE::TESDataHandler::GetSingleton();
		while (f.tellg() < size) {
			std::int64_t  gpos = f.tellg();
			char          gtype[4], label[4];
			std::uint32_t gsize = 0, gkind = 0;
			if (!f.read(gtype, 4) || !ReadT(f, gsize) || !f.read(label, 4) || !ReadT(f, gkind)) return;
			if (std::string(gtype, 4) != "GRUP" || gsize < 24) return;
			const std::string lab(label, 4);
			const bool        want = gkind == 0 && (lab == "EFSH" || lab == "RFCT");
			if (want) {
				f.seekg(gpos + 24);
				const std::int64_t gend = gpos + gsize;
				while (f.tellg() < gend) {
					std::int64_t rpos = f.tellg();
					char         rtype[4];
					if (!f.read(rtype, 4) || !ReadT(f, dataSize) || !ReadT(f, flags) || !ReadT(f, formID)) return;
					if (std::string(rtype, 4) == "GRUP") { f.seekg(rpos + dataSize); continue; }
					f.seekg(8, std::ios::cur);
					const std::int64_t dstart = f.tellg();
					std::string        edid;
					if (!(flags & 0x40000) && dataSize >= 6) {
						char          st[4];
						std::uint16_t ss = 0;
						if (f.read(st, 4) && ReadT(f, ss) && std::string(st, 4) == "EDID" && ss > 0 && ss < 512) {
							edid.resize(ss);
							f.read(edid.data(), ss);
							while (!edid.empty() && edid.back() == '\0') edid.pop_back();
						}
					}
					f.seekg(dstart + dataSize);
					if (edid.empty() || (formID >> 24) != masters) continue;  // only records defined in this file
					const RE::FormID raw = a_file->IsLight() ? (formID & 0xFFF) : (formID & 0xFFFFFF);
					const RE::FormID rt = dh->LookupFormID(raw, a_file->fileName);
					if (!rt) continue;
					(lab == "EFSH" ? g_shaders : g_vfx).push_back({ edid, rt });
				}
			}
			f.seekg(gpos + gsize);
		}
	}

	void ScanAll()
	{
		std::call_once(g_scanned, [] {
			auto* dh = RE::TESDataHandler::GetSingleton();
			if (!dh) return;
			for (auto* file : dh->files) {
				if (file && (file->compileIndex != 0xFF)) ScanFile(file);
			}
			auto byName = [](const Entry& a, const Entry& b) { return Lower(a.edid) < Lower(b.edid); };
			std::sort(g_shaders.begin(), g_shaders.end(), byName);
			std::sort(g_vfx.begin(), g_vfx.end(), byName);
			SKSE::log::info("SAMFx: {} effect shaders, {} visual effects", g_shaders.size(), g_vfx.size());
		});
	}

	std::vector<Entry>& List(const std::string& a_kind) { return a_kind == "vfx" ? g_vfx : g_shaders; }

	// ---------- target: the character SAM is on ----------
	RE::TESObjectREFR* FindTarget(const std::string& a_name)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!a_name.empty()) {
			RE::TESObjectREFR* best = nullptr;
			float              bestD = 1e30f;
			auto               test = [&](RE::Actor* a) {
                if (!a || !a->Is3DLoaded()) return;
                const char* n = a->GetDisplayFullName();
                if (!n || a_name != n) return;
                const float d = player ? a->GetPosition().GetDistance(player->GetPosition()) : 0.0f;
                if (d < bestD) { bestD = d; best = a; }
			};
			test(player);
			if (auto* pl = RE::ProcessLists::GetSingleton()) {
				for (auto& h : pl->highActorHandles) {
					auto ap = h.get();
					test(ap.get());
				}
			}
			if (best) return best;
		}
		if (auto sel = RE::Console::GetSelectedRef(); sel && sel->Is3DLoaded()) return sel.get();
		return player;
	}

	std::string Arg(const RE::GFxFunctionHandler::Params& p, std::uint32_t i)
	{
		return (i < p.argCount && p.args[i].IsString()) ? std::string(p.args[i].GetString()) : std::string();
	}
	double Num(const RE::GFxFunctionHandler::Params& p, std::uint32_t i)
	{
		return (i < p.argCount && p.args[i].IsNumber()) ? p.args[i].GetNumber() : -1.0;
	}
	void RetString(RE::GFxFunctionHandler::Params& p, const std::string& s)
	{
		if (p.movie && p.retVal) p.movie->CreateString(p.retVal, s.c_str());
	}

	void ApplyEntry(const std::string& a_kind, RE::FormID a_id, const std::string& a_target)
	{
		SKSE::GetTaskInterface()->AddTask([a_kind, a_id, a_target] {
			auto* ref = FindTarget(a_target);
			if (!ref) return;
			if (a_kind == "vfx") {
				if (auto* v = RE::TESForm::LookupByID<RE::BGSReferenceEffect>(a_id)) {
					if (v->data.artObject) ref->ApplyArtObject(v->data.artObject, -1.0f);
					if (v->data.effectShader) ref->ApplyEffectShader(v->data.effectShader, -1.0f);
				}
			} else if (auto* s = RE::TESForm::LookupByID<RE::TESEffectShader>(a_id)) {
				ref->ApplyEffectShader(s, -1.0f);
			}
		});
	}

	// ---------- functions visible to Flash ----------
	// Count(kind) -> number of entries ("shader" or "vfx")
	class CountFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			ScanAll();
			if (p.retVal) p.retVal->SetNumber(static_cast<double>(List(Arg(p, 0)).size()));
		}
	};
	// Name(kind, index) -> editor id
	class NameFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			ScanAll();
			auto& l = List(Arg(p, 0));
			const double i = Num(p, 1);
			RetString(p, (i >= 0 && i < l.size()) ? l[static_cast<std::size_t>(i)].edid : std::string());
		}
	};
	// Find(kind, "a|b|c") -> index of the first entry whose editor id contains a (then b, then c), or -1
	class FindFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			ScanAll();
			auto&       l = List(Arg(p, 0));
			std::string q = Arg(p, 1);
			double      found = -1;
			std::size_t start = 0;
			while (found < 0 && start <= q.size()) {
				std::size_t end = q.find('|', start);
				std::string part = Lower(q.substr(start, end == std::string::npos ? std::string::npos : end - start));
				if (!part.empty()) {
					for (std::size_t i = 0; i < l.size(); ++i)
						if (Lower(l[i].edid).find(part) != std::string::npos) { found = static_cast<double>(i); break; }
				}
				if (end == std::string::npos) break;
				start = end + 1;
			}
			if (p.retVal) p.retVal->SetNumber(found);
		}
	};
	// Apply(kind, index, targetName) -> editor id that was applied ("" if none)
	class ApplyFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			ScanAll();
			const std::string kind = Arg(p, 0);
			auto&             l = List(kind);
			const double      i = Num(p, 1);
			if (i < 0 || i >= l.size()) { RetString(p, ""); return; }
			const auto& e = l[static_cast<std::size_t>(i)];
			ApplyEntry(kind, e.id, Arg(p, 2));
			RetString(p, e.edid);
		}
	};
	// Clear(targetName) -> removes all shaders / visual effects from the character
	class ClearFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const std::string t = Arg(p, 0);
			SKSE::GetTaskInterface()->AddTask([t] {
				if (auto* ref = FindTarget(t))
					if (auto* pl = RE::ProcessLists::GetSingleton()) pl->StopAllMagicEffects(*ref);
			});
			if (p.retVal) p.retVal->SetBoolean(true);
		}
	};
	// Version() -> plugin version string (lets the menu check the plugin is installed)
	class VersionFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override { RetString(p, "1.2"); }
	};

	template <class T>
	void Add(RE::GFxMovieView* a_view, RE::GFxValue* a_root, const char* a_name)
	{
		RE::GFxValue fn;
		a_view->CreateFunction(&fn, new T());
		a_root->SetMember(a_name, fn);
	}

	bool RegisterScaleform(RE::GFxMovieView* a_view, RE::GFxValue* a_root)
	{
		const char* url = "?";
		if (a_view) {
			if (auto* def = a_view->GetMovieDef(); def && def->GetFileURL()) url = def->GetFileURL();
		}
		SKSE::log::debug("SAMFx: functions added to menu movie {}", url);
		Add<CountFn>(a_view, a_root, "Count");
		Add<NameFn>(a_view, a_root, "Name");
		Add<FindFn>(a_view, a_root, "Find");
		Add<ApplyFn>(a_view, a_root, "Apply");
		Add<ClearFn>(a_view, a_root, "Clear");
		Add<VersionFn>(a_view, a_root, "Version");
		return true;
	}
}

namespace
{
	// SAM loads its movie without SKSE's Scaleform hook, so put our functions into it ourselves
	// as _global.SAMFx whenever a menu whose movie is ScreenArcherMenu.swf opens.
	void Inject(RE::GFxMovieView* a_movie)
	{
		RE::GFxValue global;
		if (!a_movie->GetVariable(&global, "_global") || !global.IsObject()) {
			SKSE::log::warn("SAMFx: could not reach _global in SAM's movie");
			return;
		}
		RE::GFxValue obj;
		a_movie->CreateObject(&obj);
		RegisterScaleform(a_movie, &obj);
		global.SetMember("SAMFx", obj);
		SKSE::log::info("SAMFx: functions added to Screen Archer Menu");
	}

	class MenuSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		static MenuSink* Get()
		{
			static MenuSink s;
			return &s;
		}
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (!a_event || !a_event->opening) return RE::BSEventNotifyControl::kContinue;
			auto* ui = RE::UI::GetSingleton();
			if (!ui) return RE::BSEventNotifyControl::kContinue;
			auto menu = ui->GetMenu(a_event->menuName);
			if (!menu || !menu->uiMovie) return RE::BSEventNotifyControl::kContinue;
			auto*       def = menu->uiMovie->GetMovieDef();
			std::string url = (def && def->GetFileURL()) ? def->GetFileURL() : "";
			if (Lower(url).find("screenarcher") != std::string::npos) Inject(menu->uiMovie.get());
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	void SetupLog()
	{
		auto dir = SKSE::log::log_directory();
		if (!dir) return;
		auto path = *dir / "SAMFx.log";
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path.string(), true);
		auto log = std::make_shared<spdlog::logger>("SAMFx", std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(log));
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	SetupLog();
	SKSE::log::info("SAMFx 1.2 loaded");
	auto* sf = SKSE::GetScaleformInterface();
	if (!sf) {
		SKSE::log::error("SAMFx: no Scaleform interface");
		return true;
	}
	const bool ok = sf->Register(RegisterScaleform, "SAMFx");
	SKSE::log::info("SAMFx: Scaleform register {}", ok ? "ok" : "FAILED");
	SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* a_msg) {
		if (a_msg && a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
			if (auto* ui = RE::UI::GetSingleton()) {
				ui->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::Get());
				SKSE::log::info("SAMFx: watching for Screen Archer Menu");
			}
		}
	});
	return true;
}
