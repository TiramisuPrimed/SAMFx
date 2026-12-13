// More Facemorphs - Tongue Presets (MoreFacemorphsTongue.dll)
// Optional helper for the More Facemorphs SAM face presets and TongueLab.
//  * A page in the SKSE Menu Framework (Shift+F1): pick a tongue preset (shape and position) and a tongue model for a character.
//  * A hotkey that cycles the presets for that character.
//  * Automatic: the (HDT) faces carry a tiny invisible marker (the "K" mouth shape at 1-6 %); when a face with a marker is on a
//    character, the matching preset is applied.
//  * Hold face (hold.cpp): a face set in SAM stays exactly as it is (no blinking, no other mod changing it) until reset in SAM.
// TongueLab is not changed: presets are written into TongueLab's own per-character file (Data\SKSE\Plugins\TongueLab\<plugin>_<id>.toml),
// which TongueLab re-reads by itself within about 2.5 seconds. Lines this plugin writes end in "# [MFT]"; a line it replaced is kept
// as "# MFT-was: ..." and put back when the preset is removed.
// License: GPL-3.0 (same as SAMFx). SKSEMenuFramework.h is from SKSE Menu Framework 3 (QTR-Modding, GPL-3.0).
#include "pch.h"

#include "SKSEMenuFramework.h"
#include "hold.h"

namespace
{
	constexpr auto kVersion = "1.5.1";
	const std::filesystem::path kRoot{ "Data/SKSE/Plugins/MoreFacemorphsTongue" };
	const std::filesystem::path kPresetDir = kRoot / "Presets";
	const std::filesystem::path kSettingsFile = kRoot / "Settings.ini";
	const std::filesystem::path kTongueLabDir{ "Data/SKSE/Plugins/TongueLab" };
	constexpr std::string_view kTag = "# [MFT]";
	constexpr std::string_view kWas = "# MFT-was: ";
	constexpr int kPhonemeK = 9;   // expression marker: K at 1-20 %
	constexpr int kPhonemeI = 8;   // variant marker: I at 1-10 % (the face's number inside its expression)  // Aah 0, BigAah 1, BMP 2, ChJSh 3, DST 4, Eee 5, Eh 6, FV 7, I 8, K 9, N 10, Oh 11, OohQ 12, R 13, Th 14, W 15

	// ---------------------------------------------------------------- small string helpers
	std::string Lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	}
	std::string Trim(std::string_view s)
	{
		std::size_t a = 0, b = s.size();
		while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
		while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
		return std::string(s.substr(a, b - a));
	}
	bool StartsWith(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.substr(0, p.size()) == p; }
	bool Contains(std::string_view s, std::string_view p) { return s.find(p) != std::string_view::npos; }
	std::string StripComment(const std::string& line)
	{
		bool inQ = false;
		for (std::size_t i = 0; i < line.size(); ++i) {
			if (line[i] == '"') inQ = !inQ;
			else if (line[i] == '#' && !inQ) return line.substr(0, i);
		}
		return line;
	}
	std::string Unquote(std::string v)
	{
		v = Trim(v);
		if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
		return v;
	}
	bool IsNumber(const std::string& v)
	{
		if (v.empty()) return false;
		std::size_t i = (v[0] == '+' || v[0] == '-') ? 1 : 0;
		bool digit = false, dot = false;
		for (; i < v.size(); ++i) {
			if (std::isdigit(static_cast<unsigned char>(v[i]))) digit = true;
			else if (v[i] == '.' && !dot) dot = true;
			else return false;
		}
		return digit;
	}

	// ---------------------------------------------------------------- what TongueLab reads per character
	// section -> keys (TongueLab 1.2.0, NpcCore.cpp). Anything else in a preset file is skipped and logged.
	const std::map<std::string, std::vector<std::string>> kKnown = {
		{ "Mouth", { "OpenThreshold", "CloseThreshold", "FaceLabOpen", "FaceLabClose", "ShowDelay", "HideDelay", "FollowFaceLab" } },
		{ "Slide", { "OutSeconds", "InSeconds", "Distance", "ExtendedX", "ExtendedY", "ExtendedZ", "AskX", "AskY", "AskZ", "AskOver",
					   "OffsetX", "OffsetZ", "Ease", "Enabled" } },
		{ "Visual", { "Size", "Length", "Width", "Thickness", "Tilt" } },
		{ "Tongue", { "Model", "Use" } },
	};
	bool Canonical(std::string& a_section, std::string& a_key)
	{
		for (const auto& [sec, keys] : kKnown) {
			if (Lower(sec) != Lower(a_section)) continue;
			for (const auto& k : keys) {
				if (Lower(k) == Lower(a_key)) {
					a_section = sec;
					a_key = k;
					return true;
				}
			}
		}
		return false;
	}

	// ---------------------------------------------------------------- presets
	struct Value
	{
		std::string section, key, text;
	};
	struct Preset
	{
		std::string        name;
		std::string        model;  // Halo tongue mesh to wear, e.g. "linga4" (empty = keep the tongue that is on)
		std::vector<int>   faces;  // face markers (K values) that switch to this preset automatically
		int                order{ 100 };
		bool               hidden{ false };  // in Presets\Faces: made for one face, used automatically, not listed in the menu
		std::vector<Value> values;
	};

	bool LoadPreset(const std::filesystem::path& a_path, Preset& a_out)
	{
		std::ifstream in(a_path, std::ios::binary);
		if (!in) return false;
		a_out = Preset{};
		a_out.name = a_path.stem().string();
		std::string line, section;
		while (std::getline(in, line)) {
			line = Trim(StripComment(line));
			if (line.empty()) continue;
			if (line.front() == '[' && line.back() == ']') {
				section = Trim(std::string_view(line).substr(1, line.size() - 2));
				continue;
			}
			const auto eq = line.find('=');
			if (eq == std::string::npos) continue;
			std::string key = Trim(std::string_view(line).substr(0, eq));
			std::string val = Trim(std::string_view(line).substr(eq + 1));
			if (Lower(section) == "preset") {
				if (Lower(key) == "name") a_out.name = Unquote(val);
				else if (Lower(key) == "model") a_out.model = Unquote(val);
				else if (Lower(key) == "order") a_out.order = std::atoi(val.c_str());
				else if (Lower(key) == "faces") {
					std::string num;
					for (char c : val + ",") {
						if (std::isdigit(static_cast<unsigned char>(c))) num += c;
						else if (!num.empty()) {
							a_out.faces.push_back(std::atoi(num.c_str()));
							num.clear();
						}
					}
				}
				continue;
			}
			std::string sec = section;
			if (!Canonical(sec, key)) {
				logs::warn("{}: [{}] {} is not a TongueLab setting, skipped", a_path.filename().string(), section, key);
				continue;
			}
			const std::string lv = Lower(val);
			if (!IsNumber(val) && lv != "true" && lv != "false") {
				logs::warn("{}: {} = {} is not a number, skipped", a_path.filename().string(), key, val);
				continue;
			}
			a_out.values.push_back({ sec, key, val });
		}
		return true;
	}

	// ---------------------------------------------------------------- settings
	struct Settings
	{
		bool autoFaces{ true };
		int  target{ 0 };  // 0 you, 1 the character selected in the console, 2 the character under the crosshair
		int  hotkey{ 0 };  // DirectInput scan code, 0 = off
		bool messages{ true };
		bool holdFaces{ true };  // keep a face set in SAM as it is until it is reset in SAM
	};

	// ---------------------------------------------------------------- shared state (game thread <-> menu thread)
	std::mutex               g_mx;
	std::vector<Preset>      g_presets;
	Settings                 g_set;
	std::vector<std::string> g_tongues;  // TongueLab's list, in the order its "Use" numbers count
	bool                     g_tongueLab{ false };
	struct TargetInfo
	{
		std::string name, file, preset, error, worn;
		int         use{ -1 };
		int         marker{ 0 };
	};
	TargetInfo  g_target;
	std::string g_status;

	void LoadPresets()
	{
		std::vector<Preset> list;
		std::error_code     ec;
		for (std::filesystem::recursive_directory_iterator it(kPresetDir, ec), end; !ec && it != end; it.increment(ec)) {
			if (!it->is_regular_file(ec) || Lower(it->path().extension().string()) != ".toml") continue;
			Preset p;
			if (!LoadPreset(it->path(), p)) continue;
			p.hidden = it->path().parent_path().lexically_normal() != kPresetDir.lexically_normal();
			list.push_back(std::move(p));
		}
		std::sort(list.begin(), list.end(), [](const Preset& a, const Preset& b) { return a.order != b.order ? a.order < b.order : a.name < b.name; });
		const auto hidden = std::count_if(list.begin(), list.end(), [](const Preset& p) { return p.hidden; });
		logs::info("{} tongue preset(s) in {} ({} in the menu, {} made for single faces)", list.size(), kPresetDir.string(), list.size() - hidden, hidden);
		for (const auto& p : list) {
			if (p.hidden) continue;
			std::string faces;
			for (int f : p.faces) faces += (faces.empty() ? "" : ",") + std::to_string(f);
			logs::info("  {} (tongue {}, {} value(s), faces {})", p.name, p.model.empty() ? std::string("kept") : p.model, p.values.size(), faces.empty() ? std::string("none") : faces);
		}
		std::lock_guard lk(g_mx);
		g_presets = std::move(list);
	}

	void LoadSettings()
	{
		Settings      s;
		std::ifstream in(kSettingsFile);
		std::string   line;
		while (std::getline(in, line)) {
			line = Trim(StripComment(line));
			const auto eq = line.find('=');
			if (eq == std::string::npos) continue;
			const auto k = Lower(Trim(std::string_view(line).substr(0, eq)));
			const auto v = std::atoi(Trim(std::string_view(line).substr(eq + 1)).c_str());
			if (k == "auto") s.autoFaces = v != 0;
			else if (k == "target") s.target = std::clamp(v, 0, 2);
			else if (k == "hotkey") s.hotkey = std::clamp(v, 0, 255);
			else if (k == "messages") s.messages = v != 0;
			else if (k == "hold") s.holdFaces = v != 0;
		}
		std::lock_guard lk(g_mx);
		g_set = s;
	}

	void SaveSettings(const Settings& s)
	{
		std::error_code ec;
		std::filesystem::create_directories(kRoot, ec);
		std::ofstream out(kSettingsFile, std::ios::trunc);
		out << "; More Facemorphs - Tongue Presets. Changed by the Shift+F1 page; safe to edit by hand.\n"
			<< "Auto = " << (s.autoFaces ? 1 : 0) << "      ; 1 = (HDT) faces switch the tongue preset by themselves\n"
			<< "Target = " << s.target << "    ; 0 you, 1 the character selected in the console, 2 the one under the crosshair\n"
			<< "Hotkey = " << s.hotkey << "    ; DirectInput scan code that cycles the presets, 0 = off\n"
			<< "Messages = " << (s.messages ? 1 : 0) << "  ; 1 = show a short message when a preset is applied\n"
			<< "Hold = " << (s.holdFaces ? 1 : 0) << "      ; 1 = a face set in SAM stays exactly as it is until you reset it in SAM\n";
	}

	// ---------------------------------------------------------------- TongueLab's exports (tongue list)
	using CountFn = int (*)();
	using NameFn = int (*)(int, char*, int);
	CountFn g_tlCount{ nullptr };
	NameFn  g_tlName{ nullptr };

	void FindTongueLab()
	{
		if (auto* m = ::GetModuleHandleW(L"TongueLab")) {
			g_tlCount = reinterpret_cast<CountFn>(::GetProcAddress(m, "TongueLab_TongueCount"));
			g_tlName = reinterpret_cast<NameFn>(::GetProcAddress(m, "TongueLab_TongueName"));
		}
		logs::info("TongueLab {}", (g_tlCount && g_tlName) ? "found" : "NOT found (the tongue list is unavailable; presets still work if TongueLab loads)");
	}

	void RefreshTongues()
	{
		std::vector<std::string> list;
		if (g_tlCount && g_tlName) {
			const int n = g_tlCount();
			for (int i = 0; i < n && i < 200; ++i) {
				char buf[256]{};
				if (g_tlName(i, buf, sizeof(buf))) list.emplace_back(buf);
			}
		}
		std::lock_guard lk(g_mx);
		g_tongues = std::move(list);
		g_tongueLab = g_tlCount != nullptr;
	}

	// ---------------------------------------------------------------- TongueLab's per-character file
	std::string MakeKey(std::string_view a_plugin, std::uint32_t a_localId)  // same as TongueLab's NpcCore::MakeKey
	{
		std::string p;
		for (char c : a_plugin) p += (c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') ? '_' : c;
		return std::format("{}_{:06X}", p, a_localId & 0xFFFFFFu);
	}

	std::optional<std::filesystem::path> FileFor(RE::Actor* a_actor, std::string* a_why)
	{
		if (!a_actor) {
			if (a_why) *a_why = "no character";
			return std::nullopt;
		}
		auto* base = a_actor->GetActorBase();
		auto* file = base ? base->GetFile(0) : nullptr;
		if (!file) {
			if (a_why) *a_why = "this character has no plugin, so TongueLab cannot give it settings of its own";
			return std::nullopt;
		}
		return kTongueLabDir / (MakeKey(file->GetFilename(), base->GetLocalFormID()) + ".toml");
	}

	std::vector<std::string> ReadLines(const std::filesystem::path& a_path)
	{
		std::vector<std::string> lines;
		std::ifstream            in(a_path, std::ios::binary);
		std::string              line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			lines.push_back(line);
		}
		return lines;
	}

	// written under a temporary name first and then swapped in, so TongueLab never reads a half-written file
	bool WriteLines(const std::filesystem::path& a_path, const std::vector<std::string>& a_lines)
	{
		std::error_code ec;
		std::filesystem::create_directories(a_path.parent_path(), ec);
		auto tmp = a_path;
		tmp += ".mft-tmp";
		{
			std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
			if (!out) return false;
			for (const auto& l : a_lines) out << l << "\r\n";
			if (!out) return false;
		}
		if (::MoveFileExW(tmp.wstring().c_str(), a_path.wstring().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
		std::filesystem::rename(tmp, a_path, ec);
		if (!ec) return true;
		std::filesystem::remove(tmp, ec);
		return false;
	}

	std::string SectionOf(const std::string& l)
	{
		const auto t = Trim(StripComment(l));
		return (t.size() > 2 && t.front() == '[' && t.back() == ']') ? Trim(std::string_view(t).substr(1, t.size() - 2)) : std::string{};
	}
	std::string KeyOf(const std::string& l)
	{
		const auto t = Trim(l);
		if (t.empty() || t.front() == '#' || t.front() == '[') return {};
		const auto eq = t.find('=');
		return eq == std::string::npos ? std::string{} : Trim(std::string_view(t).substr(0, eq));
	}

	// takes out every line this plugin wrote and puts back the lines it had replaced
	void Restore(std::vector<std::string>& a_lines)
	{
		std::vector<std::string> out;
		for (const auto& l : a_lines) {
			if (Contains(l, kTag)) continue;  // preset lines, and sections this plugin created
			const std::string line = StartsWith(l, kWas) ? l.substr(kWas.size()) : l;
			if (Trim(line).empty() && !out.empty() && Trim(out.back()).empty()) continue;  // no piles of blank lines
			out.push_back(line);
		}
		while (!out.empty() && Trim(out.back()).empty()) out.pop_back();
		a_lines = std::move(out);
	}

	void SetValue(std::vector<std::string>& a_lines, const std::string& a_section, const std::string& a_key, const std::string& a_text, const std::string* a_presetName)
	{
		const std::string newLine = a_presetName ? std::format("{} = {}   {} {}", a_key, a_text, kTag, *a_presetName) : std::format("{} = {}", a_key, a_text);
		std::size_t head = a_lines.size();
		for (std::size_t i = 0; i < a_lines.size(); ++i) {
			if (Lower(SectionOf(a_lines[i])) == Lower(a_section)) {
				head = i;
				break;
			}
		}
		if (head == a_lines.size()) {
			if (!a_lines.empty() && !Trim(a_lines.back()).empty()) a_lines.emplace_back();
			a_lines.push_back(a_presetName ? std::format("[{}]   {}", a_section, kTag) : "[" + a_section + "]");
			a_lines.push_back(newLine);
			return;
		}
		std::size_t end = head + 1;
		while (end < a_lines.size() && SectionOf(a_lines[end]).empty()) ++end;
		for (std::size_t i = head + 1; i < end; ++i) {
			if (Lower(KeyOf(a_lines[i])) != Lower(a_key)) continue;
			if (a_presetName) {
				a_lines[i] = std::string(kWas) + a_lines[i];
				a_lines.insert(a_lines.begin() + static_cast<std::ptrdiff_t>(i) + 1, newLine);
			} else {
				a_lines[i] = newLine;
			}
			return;
		}
		std::size_t at = end;
		while (at > head + 1 && Trim(a_lines[at - 1]).empty()) --at;
		a_lines.insert(a_lines.begin() + static_cast<std::ptrdiff_t>(at), newLine);
	}

	std::string CurrentPreset(const std::vector<std::string>& a_lines)
	{
		const std::string head = std::string(kTag) + " preset: ";
		for (const auto& l : a_lines) {
			if (StartsWith(l, head)) {
				auto rest = l.substr(head.size());
				const auto cut = rest.find("  (");
				return Trim(cut == std::string::npos ? rest : rest.substr(0, cut));
			}
		}
		return {};
	}

	int CurrentUse(const std::vector<std::string>& a_lines)
	{
		std::string section;
		for (const auto& l : a_lines) {
			if (auto s = SectionOf(l); !s.empty()) {
				section = Lower(s);
				continue;
			}
			if (section == "tongue" && Lower(KeyOf(l)) == "use") {
				const auto v = Trim(StripComment(l.substr(l.find('=') + 1)));
				return std::atoi(v.c_str());
			}
		}
		return 0;
	}

	std::vector<std::string> NewFile(RE::Actor* a_actor)
	{
		std::string name = a_actor && a_actor->GetDisplayFullName() ? a_actor->GetDisplayFullName() : "";
		name.erase(std::remove(name.begin(), name.end(), '"'), name.end());
		return { "# TongueLab - tongue settings for one character. Created by More Facemorphs - Tongue Presets; TongueLab reads it as usual.",
			std::format("name = \"{}\"", name) };
	}

	void Message(const std::string& a_text, bool a_hud)
	{
		logs::info("{}", a_text);
		{
			std::lock_guard lk(g_mx);
			g_status = a_text;
		}
		bool show;
		{
			std::lock_guard lk(g_mx);
			show = g_set.messages;
		}
		if (a_hud && show) RE::SendHUDMessage::ShowHUDMessage(a_text.c_str());
	}

	// ---------------------------------------------------------------- the tongue a preset wears
	// found by its mesh file (e.g. "linga4" = morten\lingas\linga4.nif), so load order and item names do not matter
	RE::TESObjectARMO* FindTongueArmor(const std::string& a_model)
	{
		static std::unordered_map<std::string, RE::TESObjectARMO*> cache;
		std::string want = Lower(a_model);
		std::replace(want.begin(), want.end(), '/', '\\');
		if (!want.ends_with(".nif")) want += ".nif";
		if (auto it = cache.find(want); it != cache.end()) return it->second;
		RE::TESObjectARMO* found = nullptr;
		if (auto* dh = RE::TESDataHandler::GetSingleton()) {
			for (auto* armo : dh->GetFormArray<RE::TESObjectARMO>()) {
				if (!armo || found) continue;
				for (auto* arma : armo->armorAddons) {
					if (!arma || found) continue;
					for (auto& m : arma->bipedModels) {
						const char* p = m.GetModel();
						if (!p || !*p) continue;
						std::string path = Lower(p);
						std::replace(path.begin(), path.end(), '/', '\\');
						if (path == want || path.ends_with("\\" + want)) {
							found = armo;
							break;
						}
					}
				}
			}
		}
		logs::info("tongue mesh {}: {}", want, found ? std::format("{} [{:08X}]", found->GetName(), found->GetFormID()) : std::string("NOT found (is HALOS Human HDT Tongues installed?)"));
		cache[want] = found;
		return found;
	}

	// Papyrus Actor.QueueNiNodeUpdate: the engine builds the model of a just-equipped item at once. Without it, an item equipped while
	// a menu (SAM, the Shift+F1 page) holds the game can stay invisible until the game runs again. TongueLab does the same for its tongues.
	void QueueNiNodeUpdate(RE::Actor* a_actor)
	{
		auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
		auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
		if (!a_actor || !policy) return;
		const auto handle = policy->GetHandleForObject(static_cast<RE::VMTypeID>(a_actor->GetFormType()), a_actor);
		if (handle == policy->EmptyHandle()) return;
		Hold::KeepFace(a_actor);  // the rebuild gives her new face data with nothing set: the face set now is put back right after
		RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none;
		vm->DispatchMethodCall(handle, "Actor", "QueueNiNodeUpdate", RE::MakeFunctionArguments(), none);
		logs::info("{}: model rebuild requested", a_actor->GetDisplayFullName());
	}

	// a_added: set to true when the tongue was not in her inventory and the plugin added it (so it is removed again later)
	bool WearTongue(RE::Actor* a_actor, RE::TESObjectARMO* a_armor, bool* a_added = nullptr)
	{
		if (a_added) *a_added = false;
		if (!a_actor || !a_armor || a_actor->GetWornArmor(a_armor->GetFormID())) return false;
		const auto counts = a_actor->GetInventoryCounts([a_armor](RE::TESBoundObject& o) { return &o == a_armor; });
		if (counts.empty() || counts.begin()->second <= 0) {
			a_actor->AddObjectToContainer(a_armor, nullptr, 1, nullptr);
			if (a_added) *a_added = true;
		}
		if (auto* em = RE::ActorEquipManager::GetSingleton()) em->EquipObject(a_actor, a_armor, nullptr, 1, nullptr, false, false, false, true);
		logs::info("{}: wears {}", a_actor->GetDisplayFullName(), a_armor->GetName());
		QueueNiNodeUpdate(a_actor);
		return true;
	}

	// a_remove: the plugin added it to her inventory, so it goes again. a_rebuild: false when another tongue is put on right after.
	void TakeOffTongue(RE::Actor* a_actor, const std::string& a_model, bool a_remove, bool a_rebuild = true)
	{
		auto* armor = a_model.empty() ? nullptr : FindTongueArmor(a_model);
		if (!a_actor || !armor) return;
		const bool worn = a_actor->GetWornArmor(armor->GetFormID()) != nullptr;
		if (worn) {
			if (auto* em = RE::ActorEquipManager::GetSingleton()) em->UnequipObject(a_actor, armor, nullptr, 1, nullptr, false, false, false, true);
		}
		if (a_remove) {
			const auto counts = a_actor->GetInventoryCounts([armor](RE::TESBoundObject& o) { return &o == armor; });
			if (!counts.empty() && counts.begin()->second > 0) a_actor->RemoveItem(armor, 1, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
		}
		if (!worn && !a_remove) return;
		logs::info("{}: took off {} (put on by a preset)", a_actor->GetDisplayFullName(), armor->GetName());
		if (a_rebuild) QueueNiNodeUpdate(a_actor);
	}

	// the first line of a file with a preset on:  # [MFT] preset: <name>  (auto; tongue linga10 added; More Facemorphs - ...)
	//   auto            = switched on by an (HDT) face, so it is removed again when the face goes
	//   tongue X        = the tongue the plugin put on, so it is taken off again when the preset is removed or another tongue is needed
	//   tongue X added  = and the plugin also added it to her inventory, so it is removed from there too
	struct Header
	{
		std::string preset, tongue;
		bool        automatic{ false };
		bool        added{ false };
	};
	Header ReadHeader(const std::vector<std::string>& a_lines)
	{
		Header      h;
		const std::string head = std::string(kTag) + " preset: ";
		for (const auto& l : a_lines) {
			if (!StartsWith(l, head)) continue;
			const auto rest = l.substr(head.size());
			const auto cut = rest.find("  (");
			h.preset = Trim(cut == std::string::npos ? rest : rest.substr(0, cut));
			if (cut != std::string::npos) {
				std::stringstream parts(rest.substr(cut + 3));
				std::string       part;
				while (std::getline(parts, part, ';')) {
					part = Trim(part);
					if (part == "auto") h.automatic = true;
					else if (StartsWith(part, "tongue ")) {
						std::string t = Trim(part.substr(7));
						if (t.ends_with(" added")) {
							h.added = true;
							t = Trim(t.substr(0, t.size() - 6));
						}
						h.tongue = t;
					}
				}
			}
			break;
		}
		return h;
	}

	// a key the user sets by hand: drop what a preset wrote or put aside for it, so the key appears only once
	void DropManaged(std::vector<std::string>& a_lines, const std::string& a_section, const std::string& a_key)
	{
		std::string section;
		std::vector<std::string> out;
		for (const auto& l : a_lines) {
			if (auto sct = SectionOf(l); !sct.empty()) section = Lower(sct);
			if (section == Lower(a_section)) {
				const std::string plain = StartsWith(l, kWas) ? l.substr(kWas.size()) : l;
				if ((Contains(l, kTag) || StartsWith(l, kWas)) && Lower(KeyOf(plain)) == Lower(a_key)) continue;
			}
			out.push_back(l);
		}
		a_lines = std::move(out);
	}

	// TongueLab's tongue pick for a character before a preset: her own file, then _default / _generic, then TongueLab.toml.
	// With a pick (> 0) TongueLab swaps any other worn tongue for it, until it has re-read the preset's "Use = 0" (it re-reads
	// every 2.5 s). Putting the preset's tongue on before that makes TongueLab swap it away (1.5.0: the tongue went missing).
	std::optional<int> UseIn(const std::vector<std::string>& a_lines)
	{
		std::string section;
		for (const auto& l : a_lines) {
			if (auto sct = SectionOf(l); !sct.empty()) {
				section = Lower(sct);
				continue;
			}
			if (section == "tongue" && Lower(KeyOf(l)) == "use") return std::atoi(Trim(StripComment(l.substr(l.find('=') + 1))).c_str());
		}
		return std::nullopt;
	}
	int TongueLabPick(const std::vector<std::string>& a_own)
	{
		if (auto u = UseIn(a_own)) return *u;
		std::error_code ec;
		for (const char* f : { "_default.toml", "_generic.toml" }) {
			const auto path = kTongueLabDir / f;
			if (std::filesystem::exists(path, ec))
				if (auto u = UseIn(ReadLines(path))) return *u;
		}
		const std::filesystem::path global{ "Data/SKSE/Plugins/TongueLab.toml" };
		if (std::filesystem::exists(global, ec))
			if (auto u = UseIn(ReadLines(global))) return *u;
		return 0;
	}

	// a tongue that goes on a little later (once TongueLab has read the preset)
	struct PendingWear
	{
		std::string                           preset;
		bool                                  automatic{ false };
		std::chrono::steady_clock::time_point due;
	};
	std::unordered_map<RE::FormID, PendingWear> g_pendingWear;  // game thread only

	// a_preset == nullptr: remove the preset (back to the character's own settings, and off with the tongue the plugin put on)
	bool ApplyPreset(RE::Actor* a_actor, const Preset* a_preset, bool a_hud, bool a_automatic = false)
	{
		std::string why;
		const auto  path = FileFor(a_actor, &why);
		const char* who = a_actor && a_actor->GetDisplayFullName() ? a_actor->GetDisplayFullName() : "?";
		if (!path) {
			Message(std::format("Tongue preset not applied: {}", why), a_hud);
			return false;
		}
		std::error_code ec;
		auto            lines = std::filesystem::exists(*path, ec) ? ReadLines(*path) : NewFile(a_actor);
		const Header    before = ReadHeader(lines);
		Restore(lines);
		std::string ourTongue;  // the tongue this plugin put on and still has to take off one day
		bool        ourAdded = false;
		if (!before.tongue.empty()) {
			if (auto* old = FindTongueArmor(before.tongue); old && a_actor->GetWornArmor(old->GetFormID())) {
				ourTongue = before.tongue;
				ourAdded = before.added;
			}
		}
		g_pendingWear.erase(a_actor->GetFormID());
		if (a_preset) {
			if (!a_preset->model.empty()) {
				if (auto* armor = FindTongueArmor(a_preset->model)) {
					const bool wearing = a_actor->GetWornArmor(armor->GetFormID()) != nullptr;
					if (!wearing && before.preset.empty() && TongueLabPick(lines) > 0) {
						// TongueLab still has her own tongue pick: the tongue goes on once it has read "Use = 0" below
						g_pendingWear[a_actor->GetFormID()] = { a_preset->name, a_automatic, std::chrono::steady_clock::now() + std::chrono::milliseconds(3200) };
						logs::info("{}: {} goes on in 3 seconds, once TongueLab has read the preset (she has a tongue picked in TongueLab)", who, armor->GetName());
					} else {
						if (!ourTongue.empty() && Lower(ourTongue) != Lower(a_preset->model)) {  // this preset wears another tongue: ours comes off first
							TakeOffTongue(a_actor, ourTongue, ourAdded, false);
							ourTongue.clear();
							ourAdded = false;
						}
						bool added = false;
						if (WearTongue(a_actor, armor, &added)) {
							ourTongue = a_preset->model;
							ourAdded = added;
						}
					}
					SetValue(lines, "Tongue", "Use", "0", &a_preset->name);  // "not chosen": TongueLab keeps the tongue that is worn
				}
			}
			for (const auto& v : a_preset->values) SetValue(lines, v.section, v.key, v.text, &a_preset->name);
			lines.insert(lines.begin(), std::format("{} preset: {}  ({}{}More Facemorphs - Tongue Presets: lines marked [MFT] are the preset, lines marked MFT-was come back when it is removed)",
											kTag, a_preset->name, a_automatic ? "auto; " : "",
											ourTongue.empty() ? std::string{} : "tongue " + ourTongue + (ourAdded ? " added" : "") + "; "));
		}
		if (!WriteLines(*path, lines)) {
			Message(std::format("Tongue preset: could not write {}", path->string()), a_hud);
			return false;
		}
		if (!a_preset) TakeOffTongue(a_actor, ourTongue, ourAdded);
		Message(a_preset ? std::format("{}: tongue preset {}", who, a_preset->name)
						 : std::format("{}: tongue back to her own settings{}", who, ourTongue.empty() ? "" : " (tongue taken off)"),
			a_hud);
		return true;
	}

	bool SetTongueUse(RE::Actor* a_actor, int a_use)
	{
		std::string why;
		const auto  path = FileFor(a_actor, &why);
		if (!path) {
			Message(std::format("Tongue not set: {}", why), true);
			return false;
		}
		std::error_code ec;
		auto            lines = std::filesystem::exists(*path, ec) ? ReadLines(*path) : NewFile(a_actor);
		DropManaged(lines, "Tongue", "Use");
		SetValue(lines, "Tongue", "Use", std::to_string(a_use), nullptr);
		const bool ok = WriteLines(*path, lines);
		Message(ok ? std::format("{}: tongue {}", a_actor->GetDisplayFullName(), a_use == 0 ? std::string("not chosen") : std::to_string(a_use))
				   : std::format("Tongue: could not write {}", path->string()),
			false);
		return ok;
	}

	// ---------------------------------------------------------------- characters
	RE::Actor* ResolveTarget(int a_mode)
	{
		if (a_mode == 1) {
			auto ref = RE::Console::GetSelectedRef();
			return ref ? ref->As<RE::Actor>() : nullptr;
		}
		if (a_mode == 2) {
			if (auto* pick = RE::CrosshairPickData::GetSingleton()) {
				auto ref = pick->GetActiveTarget().get();
				return ref ? ref->As<RE::Actor>() : nullptr;
			}
			return nullptr;
		}
		return RE::PlayerCharacter::GetSingleton();
	}

	template <class F>
	void ForEachLoadedActor(F&& a_fn)
	{
		if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->Is3DLoaded()) a_fn(player);
		if (auto* pl = RE::ProcessLists::GetSingleton()) {
			for (auto& h : pl->highActorHandles) {
				auto a = h.get();
				if (a && a->Is3DLoaded()) a_fn(a.get());
			}
		}
	}

	// the marker of a More Facemorphs (HDT) face, read while the mouth is in OStim's tongue pose (BigAah + Eee):
	//   K at 1-20 %  = which expression (1 Ahegao ... 14 Mind Break),   I at 1-10 % = which of its 10 faces (0 = not marked)
	// returned as one code: expression * 100 + face, e.g. 103 = Ahegao (HDT) 3; 0 = no marker
	int Percent(float a_value, int a_max)
	{
		const float m = a_value * 100.0f;
		const int   r = static_cast<int>(std::lround(m));
		return (r >= 1 && r <= a_max && std::fabs(m - static_cast<float>(r)) <= 0.25f) ? r : 0;
	}
	int ReadMarkerFrom(const RE::BSFaceGenKeyframeMultiple& k)
	{
		if (!k.values || k.count < 16) return 0;
		if (k.values[1] < 0.45f || k.values[5] < 0.35f) return 0;
		const int expr = Percent(k.values[kPhonemeK], 20);
		return expr ? expr * 100 + Percent(k.values[kPhonemeI], 10) : 0;
	}
	int ReadMarker(RE::Actor* a_actor)
	{
		auto* fg = a_actor ? a_actor->GetFaceGenAnimationData() : nullptr;
		if (!fg) return 0;
		RE::BSSpinLockGuard lock(fg->lock);
		const int shown = ReadMarkerFrom(fg->phoneme3);
		return shown ? shown : ReadMarkerFrom(fg->phenomeKeyFrame);
	}

	const char* kFaceNames[] = { "", "Ahegao", "Tongue Out", "Lip Lick", "Teasing", "Panting", "Bloodthirst Lick", "Raspberry", "Mocking",
		"Drooling", "Catching Drops", "Kitty Lick", "Succubus Tease", "Demon Tongue", "Mind Break" };
	std::string FaceName(int a_code)  // 103 -> "Ahegao (HDT) 3", 1 -> "Ahegao (HDT)"
	{
		const int expr = a_code >= 100 ? a_code / 100 : a_code, face = a_code >= 100 ? a_code % 100 : 0;
		const std::string base = (expr >= 1 && expr <= 14) ? std::string(kFaceNames[expr]) + " (HDT)" : std::format("marker {}", expr);
		return face ? std::format("{} {}", base, face) : base;
	}

	// the preset made for exactly this face, else the one for its expression
	const Preset* PresetFor(const std::vector<Preset>& a_list, int a_code)
	{
		for (const auto& p : a_list)
			if (std::find(p.faces.begin(), p.faces.end(), a_code) != p.faces.end()) return &p;
		const int expr = a_code / 100;
		for (const auto& p : a_list)
			if (std::find(p.faces.begin(), p.faces.end(), expr) != p.faces.end()) return &p;
		return nullptr;
	}

	// ---------------------------------------------------------------- automatic switching
	struct AutoState
	{
		int  candidate{ 0 }, count{ 0 }, applied{ 0 }, empty{ 0 };
		int  gone{ 0 }, rewears{ 0 };  // checks with no tongue worn while the face's preset is on; times it was put back
		bool checked{ false };  // this run of faces without a marker was already checked for an automatic preset to remove
	};
	std::unordered_map<RE::FormID, AutoState> g_auto;  // game thread only

	void NoteManual(RE::Actor* a_actor)
	{
		if (a_actor) g_auto[a_actor->GetFormID()].applied = ReadMarker(a_actor);  // the face that is on now does not override a manual choice
	}

	// the face's preset is on but no tongue is worn any more (something took it off): put it back, at most 3 times per face
	void CheckTongue(RE::Actor* a_actor, AutoState& a_st, const std::vector<Preset>& a_presets, int a_code)
	{
		if (g_pendingWear.contains(a_actor->GetFormID())) return;
		if (a_actor->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kModFaceJewelry)) {
			a_st.gone = 0;
			return;
		}
		if (++a_st.gone < 8 || a_st.rewears >= 3) return;  // 2 seconds without a tongue
		a_st.gone = 0;
		const auto* p = PresetFor(a_presets, a_code);
		if (!p || p->model.empty()) return;
		const auto path = FileFor(a_actor, nullptr);
		std::error_code ec;
		if (!path || !std::filesystem::exists(*path, ec) || ReadHeader(ReadLines(*path)).preset != p->name) return;  // you changed it: leave it
		++a_st.rewears;
		logs::info("{}: the tongue of {} was taken off by something else: putting it back on ({} of 3)", a_actor->GetDisplayFullName(), p->name, a_st.rewears);
		ApplyPreset(a_actor, p, false, true);
	}

	void PendingTick()
	{
		if (g_pendingWear.empty()) return;
		const auto              now = std::chrono::steady_clock::now();
		std::vector<RE::FormID> due;
		for (const auto& [id, pw] : g_pendingWear)
			if (now >= pw.due) due.push_back(id);
		for (auto id : due) {
			const PendingWear pw = g_pendingWear[id];
			g_pendingWear.erase(id);
			auto* a = RE::TESForm::LookupByID<RE::Actor>(id);
			if (!a || !a->Is3DLoaded()) continue;
			const auto      path = FileFor(a, nullptr);
			std::error_code ec;
			if (!path || !std::filesystem::exists(*path, ec) || ReadHeader(ReadLines(*path)).preset != pw.preset) continue;  // changed since
			std::vector<Preset> presets;
			{
				std::lock_guard lk(g_mx);
				presets = g_presets;
			}
			const auto it = std::find_if(presets.begin(), presets.end(), [&](const Preset& p) { return p.name == pw.preset; });
			if (it != presets.end()) ApplyPreset(a, &*it, false, pw.automatic);  // TongueLab has "Use = 0" now: the tongue goes on
		}
	}

	void AutoTick()
	{
		bool                on;
		std::vector<Preset> presets;
		{
			std::lock_guard lk(g_mx);
			on = g_set.autoFaces;
			if (on) presets = g_presets;
		}
		if (!on) return;
		ForEachLoadedActor([&](RE::Actor* a) {
			auto&     st = g_auto[a->GetFormID()];
			const int r = ReadMarker(a);
			if (r == 0) {
				st.candidate = st.count = 0;
				if (++st.empty >= 3) st.applied = 0;  // face changed to one without a marker: the next marked face applies again
				if (st.empty >= 6 && !st.checked) {   // 1.5 s without an (HDT) face (SAM reset, another face, an OStim scene)
					st.checked = true;
					std::error_code ec;
					if (const auto path = FileFor(a, nullptr); path && std::filesystem::exists(*path, ec)) {
						if (ReadHeader(ReadLines(*path)).automatic) ApplyPreset(a, nullptr, true);  // only what an (HDT) face switched on
					}
				}
				return;
			}
			st.empty = 0;
			st.checked = false;
			st.count = (r == st.candidate) ? st.count + 1 : 1;
			st.candidate = r;
			if (st.applied == r) {  // this face's preset is on already: only make sure its tongue is still worn
				CheckTongue(a, st, presets, r);
				return;
			}
			if (st.count < 3) return;  // must hold for 3 checks (0.75 s), so lip sync or a passing value never triggers it
			st.applied = r;
			st.gone = st.rewears = 0;
			if (const auto* p = PresetFor(presets, r)) {
				ApplyPreset(a, p, true, true);
				return;
			}
			logs::info("{}: {} has no preset (no preset file lists {} or {} under Faces)", a->GetDisplayFullName(), FaceName(r), r, r / 100);
		});
		if (g_auto.size() > 512) g_auto.clear();
	}

	// ---------------------------------------------------------------- menu info, refreshed on the game thread
	void RefreshTarget()
	{
		int mode;
		{
			std::lock_guard lk(g_mx);
			mode = g_set.target;
		}
		TargetInfo info;
		auto*      a = ResolveTarget(mode);
		if (!a) {
			info.error = mode == 1 ? "No character selected: open the console (~) and click one." : mode == 2 ? "No character under the crosshair." : "No player.";
		} else {
			info.name = a->GetDisplayFullName() ? a->GetDisplayFullName() : "?";
			if (auto* w = a->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kModFaceJewelry)) info.worn = w->GetName() ? w->GetName() : "";
			info.marker = ReadMarker(a);
			std::string why;
			if (const auto path = FileFor(a, &why)) {
				info.file = path->filename().string();
				std::error_code ec;
				if (std::filesystem::exists(*path, ec)) {
					const auto lines = ReadLines(*path);
					info.preset = CurrentPreset(lines);
					info.use = CurrentUse(lines);
				} else {
					info.use = 0;
				}
			} else {
				info.error = why;
			}
		}
		std::lock_guard lk(g_mx);
		g_target = std::move(info);
	}

	void CycleTarget()
	{
		int                 mode;
		std::vector<Preset> presets;
		{
			std::lock_guard lk(g_mx);
			mode = g_set.target;
			presets = g_presets;
		}
		auto* a = ResolveTarget(mode);
		if (!a) {
			Message("Tongue preset: no character (check the target on the Tongue Presets page)", true);
			return;
		}
		std::string current;
		if (const auto path = FileFor(a, nullptr)) {
			std::error_code ec;
			if (std::filesystem::exists(*path, ec)) current = CurrentPreset(ReadLines(*path));
		}
		std::erase_if(presets, [](const Preset& p) { return p.hidden; });
		int idx = -1;
		for (int i = 0; i < static_cast<int>(presets.size()); ++i)
			if (presets[i].name == current) idx = i;
		const int next = idx + 1;  // after the last one: no preset
		ApplyPreset(a, next < static_cast<int>(presets.size()) ? &presets[next] : nullptr, true);
		NoteManual(a);
	}

	void Tick()
	{
		static int n = 0;
		++n;
		PendingTick();
		AutoTick();
		Hold::Tick();
		if (n % 4 == 0) RefreshTarget();     // once a second
		if (n % 20 == 1) RefreshTongues();   // every 5 seconds
	}

	// ---------------------------------------------------------------- hotkey
	class InputSink : public RE::BSTEventSink<RE::InputEvent*>
	{
	public:
		static InputSink* Get()
		{
			static InputSink s;
			return &s;
		}
		RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
		{
			if (!a_event) return RE::BSEventNotifyControl::kContinue;
			int key;
			{
				std::lock_guard lk(g_mx);
				key = g_set.hotkey;
			}
			if (key == 0) return RE::BSEventNotifyControl::kContinue;
			for (auto* e = *a_event; e; e = e->next) {
				if (e->GetEventType() != RE::INPUT_EVENT_TYPE::kButton) continue;
				auto* b = e->AsButtonEvent();
				if (!b || b->GetDevice() != RE::INPUT_DEVICE::kKeyboard || !b->IsDown()) continue;
				if (static_cast<int>(b->GetIDCode()) == key) SKSE::GetTaskInterface()->AddTask([] { CycleTarget(); });
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	struct KeyName
	{
		int         code;
		const char* name;
	};
	constexpr KeyName kKeys[] = { { 0, "Off" }, { 0xB5, "Numpad /" }, { 0x37, "Numpad *" }, { 0x4A, "Numpad -" }, { 0x4E, "Numpad +" },
		{ 0x52, "Numpad 0" }, { 0x4F, "Numpad 1" }, { 0x50, "Numpad 2" }, { 0x51, "Numpad 3" }, { 0x4B, "Numpad 4" }, { 0x4C, "Numpad 5" },
		{ 0x4D, "Numpad 6" }, { 0x47, "Numpad 7" }, { 0x48, "Numpad 8" }, { 0x49, "Numpad 9" }, { 0xD2, "Insert" }, { 0xC7, "Home" },
		{ 0xC9, "Page Up" }, { 0xD3, "Delete" }, { 0xCF, "End" }, { 0xD1, "Page Down" }, { 0x43, "F9" }, { 0x44, "F10" }, { 0x57, "F11" } };
	// ---------------------------------------------------------------- the Shift+F1 page (menu thread)
	void __stdcall RenderPage()
	{
		namespace G = ImGuiMCP;
		std::vector<Preset>      presets;
		std::vector<std::string> tongues;
		Settings                 set;
		TargetInfo               t;
		std::string              status;
		bool                     tl;
		{
			std::lock_guard lk(g_mx);
			presets = g_presets;
			tongues = g_tongues;
			set = g_set;
			t = g_target;
			status = g_status;
			tl = g_tongueLab;
		}
		const Settings before = set;

		if (!tl) G::TextColored(G::ImVec4{ 1.0f, 0.55f, 0.35f, 1.0f }, "%s", "TongueLab was not found. Presets are written to its folder but only work with TongueLab installed.");

		G::SeparatorText("Character");
		static const char* kTargets[] = { "You", "The one selected in the console (~, click her)", "The one under the crosshair" };
		G::Combo("Character##target", &set.target, kTargets, 3);
		if (!t.error.empty()) {
			G::TextWrapped("%s", t.error.c_str());
		} else {
			G::TextUnformatted(std::format("{}   (TongueLab file: {})", t.name, t.file).c_str());
			G::TextUnformatted(std::format("Tongue preset now: {}", t.preset.empty() ? std::string("none (the character's own settings)") : t.preset).c_str());
			G::TextUnformatted(std::format("Tongue worn now: {}", t.worn.empty() ? std::string("none") : t.worn).c_str());
			if (t.marker) G::TextUnformatted(std::format("Face on now: {}", FaceName(t.marker)).c_str());
		}

		G::SeparatorText("Tongue preset");
		if (presets.empty()) G::TextWrapped("%s", "No preset files found in Data\\SKSE\\Plugins\\MoreFacemorphsTongue\\Presets.");
		std::size_t shown = 0;
		for (std::size_t i = 0; i < presets.size(); ++i) {
			const auto& p = presets[i];
			if (p.hidden) continue;
			if (shown++ % 3 != 0) G::SameLine();
			if (G::Button(std::format("{}##p{}", p.name, i).c_str())) {
				SKSE::GetTaskInterface()->AddTask([i] {
					int                 mode;
					std::vector<Preset> list;
					{
						std::lock_guard lk(g_mx);
						mode = g_set.target;
						list = g_presets;
					}
					if (i < list.size()) {
						auto* a = ResolveTarget(mode);
						ApplyPreset(a, &list[i], false);
						NoteManual(a);
						RefreshTarget();
					}
				});
			}
		}
		if (G::Button("No preset (the character's own settings)##none")) {
			SKSE::GetTaskInterface()->AddTask([] {
				int mode;
				{
					std::lock_guard lk(g_mx);
					mode = g_set.target;
				}
				auto* a = ResolveTarget(mode);
				ApplyPreset(a, nullptr, false);
				NoteManual(a);
				RefreshTarget();
			});
		}

		G::SeparatorText("Tongue");
		{
			std::vector<std::string> labels{ "Not chosen (the scene's own tongue)" };
			for (const auto& n : tongues) labels.push_back(n);
			std::vector<const char*> items;
			for (const auto& l : labels) items.push_back(l.c_str());
			int cur = std::clamp(t.use, 0, static_cast<int>(items.size()) - 1);
			const int was = cur;
			if (G::Combo("Tongue for this character##tongue", &cur, items.data(), static_cast<int>(items.size())) && cur != was && t.error.empty()) {
				SKSE::GetTaskInterface()->AddTask([cur] {
					int mode;
					{
						std::lock_guard lk(g_mx);
						mode = g_set.target;
					}
					if (auto* a = ResolveTarget(mode)) SetTongueUse(a, cur);
					RefreshTarget();
				});
			}
		}

		G::SeparatorText("Automatic");
		G::Checkbox("Switch the preset when a More Facemorphs (HDT) face is loaded", &set.autoFaces);
		{
			std::size_t perFace = 0;
			for (const auto& p : presets) {
				if (p.hidden) {
					++perFace;
					continue;
				}
				if (p.faces.empty()) continue;
				std::string list;
				for (int f : p.faces) list += (list.empty() ? "" : ", ") + FaceName(f);
				G::TextUnformatted(std::format("   {}  ->  {}", list, p.name).c_str());
			}
			if (perFace) G::TextWrapped("%s", std::format("   plus {} presets made for single (HDT) faces (Presets\\Faces): a face with its own preset uses that one.", perFace).c_str());
		}

		G::SeparatorText("Hold the face");
		{
			const auto hs = Hold::GetStatus();
			G::Checkbox("Keep a face set in SAM exactly as it is until you reset it in SAM##hold", &set.holdFaces);
			G::TextWrapped("%s", "No blinking, no wandering eyes, no lip sync, and no other mod or the game changing it. "
								 "It also lets go when an OStim scene starts.");
			if (!hs.problem.empty()) G::TextColored(G::ImVec4{ 1.0f, 0.55f, 0.35f, 1.0f }, "%s", hs.problem.c_str());
			if (hs.available) {
				std::string names;
				for (const auto& n : hs.held) names += (names.empty() ? "" : ", ") + n;
				G::TextUnformatted(std::format("Held now: {}", names.empty() ? std::string("nothing") : names).c_str());
				if (!hs.held.empty() && G::Button("Let go of the held faces##letgo"))
					SKSE::GetTaskInterface()->AddTask([] { Hold::LetGoAll("let go on the Tongue Presets page"); });
			}
		}

		G::SeparatorText("Hotkey");
		{
			std::vector<const char*> keys;
			int                      cur = 0;
			for (int i = 0; i < static_cast<int>(std::size(kKeys)); ++i) {
				keys.push_back(kKeys[i].name);
				if (kKeys[i].code == set.hotkey) cur = i;
			}
			if (cur == 0 && set.hotkey != 0) G::TextUnformatted(std::format("Custom key {} from Settings.ini", set.hotkey).c_str());
			if (G::Combo("Cycle the presets##key", &cur, keys.data(), static_cast<int>(keys.size()))) set.hotkey = kKeys[cur].code;
		}
		G::Checkbox("Show a short message when a preset is applied", &set.messages);

		G::Separator();
		if (G::Button("Tongue not showing? Rebuild her model")) {
			SKSE::GetTaskInterface()->AddTask([] {
				int mode;
				{
					std::lock_guard lk(g_mx);
					mode = g_set.target;
				}
				if (auto* a = ResolveTarget(mode)) {
					QueueNiNodeUpdate(a);
					Message(std::format("{}: model rebuilt", a->GetDisplayFullName()), false);
				}
			});
		}
		G::SameLine();
		if (G::Button("Reload preset files")) SKSE::GetTaskInterface()->AddTask([] { LoadPresets(); });
		if (!status.empty()) G::TextWrapped("%s", status.c_str());
		G::TextWrapped("%s", "TongueLab picks a change up within about 2.5 seconds. If you press Save in TongueLab afterwards, "
							 "the preset's values become that character's own settings.");

		if (set.target != before.target || set.autoFaces != before.autoFaces || set.hotkey != before.hotkey || set.messages != before.messages ||
			set.holdFaces != before.holdFaces) {
			{
				std::lock_guard lk(g_mx);
				g_set = set;
			}
			SaveSettings(set);
			Hold::SetEnabled(set.holdFaces);
			SKSE::GetTaskInterface()->AddTask([] { RefreshTarget(); });
		}
	}

	// ---------------------------------------------------------------- start-up
	void SetupLog()
	{
		auto dir = SKSE::log::log_directory();
		if (!dir) return;
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "MoreFacemorphsTongue.log").string(), true);
		auto log = std::make_shared<spdlog::logger>("MoreFacemorphsTongue", std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(log));
	}

	void StartTicker()
	{
		std::thread([] {
			for (;;) {
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
				SKSE::GetTaskInterface()->AddTask([] { Tick(); });
			}
		}).detach();
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	SetupLog();
	logs::info("More Facemorphs - Tongue Presets {} loaded", kVersion);
	SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* a_msg) {
		if (!a_msg) return;
		if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame || a_msg->type == SKSE::MessagingInterface::kNewGame) {
			Hold::Forget();
			return;
		}
		if (a_msg->type != SKSE::MessagingInterface::kDataLoaded) return;
		LoadSettings();
		LoadPresets();
		FindTongueLab();
		RefreshTongues();
		if (auto* input = RE::BSInputDeviceManager::GetSingleton()) input->AddEventSink(InputSink::Get());
		Hold::Install();
		{
			std::lock_guard lk(g_mx);
			Hold::SetEnabled(g_set.holdFaces);
		}
		if (SKSEMenuFramework::IsInstalled()) {
			SKSEMenuFramework::SetSection("More Facemorphs");
			SKSEMenuFramework::AddSectionItem("Tongue Presets", RenderPage);
			logs::info("page added to SKSE Menu Framework (Shift+F1 > More Facemorphs > Tongue Presets)");
		} else {
			logs::warn("SKSE Menu Framework not installed: only the hotkey and the automatic switching work");
		}
		StartTicker();
	});
	return true;
}
