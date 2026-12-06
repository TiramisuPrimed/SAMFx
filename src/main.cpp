// SAMFx - SKSE helper for the Screen Archery add-on for Screen Archer Menu.
//  * Character FX: puts base game / DLC effect shaders and art objects on the character SAM is open on.
//  * Character FX favourites: small files in Data\SAM\CharacterFX (listed by SAM's folder menu).
//  * Colour grading: real saturation / brightness / contrast / tint through the game's image space.
// SAM loads its menu without SKSE's Scaleform hook, so the functions are put into SAM's movie as _global.SAMFx.
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <spdlog/sinks/basic_file_sink.h>

#include <algorithm>
#include <functional>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <chrono>
#include <thread>
#include <utility>
#include <vector>

#include "enb.h"
#include "photo.h"

namespace
{
	std::string Lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	}

	// ---------- the character SAM is on (matched by name, nearest to the player) ----------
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

	// "File.esm|1CEA7|m": m = magic effect (hit shader + hit art), s = shader, a = art object, v = visual effect
	bool ApplySpec(const std::string& spec, const std::string& target)
	{
		const auto a = spec.find('|');
		if (a == std::string::npos) return false;
		const auto b = spec.find('|', a + 1);
		if (b == std::string::npos) return false;
		const std::string file = spec.substr(0, a);
		const RE::FormID  local = static_cast<RE::FormID>(std::strtoul(spec.substr(a + 1, b - a - 1).c_str(), nullptr, 16));
		const char        kind = b + 1 < spec.size() ? spec[b + 1] : 'm';
		auto*             dh = RE::TESDataHandler::GetSingleton();
		auto*             form = dh ? dh->LookupForm(local, file) : nullptr;
		if (!form) return false;
		const RE::FormID id = form->GetFormID();
		SKSE::GetTaskInterface()->AddTask([id, kind, target] {
			auto* ref = FindTarget(target);
			auto* f = RE::TESForm::LookupByID(id);
			if (!ref || !f) return;
			if (kind == 'm') {
				if (auto* m = f->As<RE::EffectSetting>()) {
					if (m->data.effectShader) ref->ApplyEffectShader(m->data.effectShader, -1.0f);
					if (m->data.hitEffectArt) ref->ApplyArtObject(m->data.hitEffectArt, -1.0f);
				}
			} else if (kind == 's') {
				if (auto* sh = f->As<RE::TESEffectShader>()) ref->ApplyEffectShader(sh, -1.0f);
			} else if (kind == 'a') {
				if (auto* o = f->As<RE::BGSArtObject>()) ref->ApplyArtObject(o, -1.0f);
			} else if (kind == 'v') {
				if (auto* v = f->As<RE::BGSReferenceEffect>()) {
					if (v->data.artObject) ref->ApplyArtObject(v->data.artObject, -1.0f);
					if (v->data.effectShader) ref->ApplyEffectShader(v->data.effectShader, -1.0f);
				}
			}
		});
		return true;
	}

	// ---------- favourites: Data\SAM\CharacterFX\<name>.txt containing the spec ----------
	const std::filesystem::path kFavDir = "Data\\SAM\\CharacterFX";
	std::string                 g_lastSpec, g_lastName;
	std::vector<std::string>    g_applied;  // effects put on since the last Clear (for Character FX presets)
	void Track(const std::string& a_spec)
	{
		if (std::find(g_applied.begin(), g_applied.end(), a_spec) == g_applied.end()) g_applied.push_back(a_spec);
	}

	// ---------- presets: Data\SAM\Presets\<Screen|CharacterFX>\<name>.txt ----------
	const std::filesystem::path kPresetDir = "Data\\SAM\\Presets";

	std::string SafeName(std::string n)
	{
		for (auto& c : n)
			if (std::strchr("\\/:*?\"<>|", c) || static_cast<unsigned char>(c) < 32) c = '_';
		while (!n.empty() && (n.back() == ' ' || n.back() == '.')) n.pop_back();
		return n.empty() ? std::string("Effect") : n;
	}
	std::string StemOf(std::string a)  // "Name", "Name.txt" or "Data\SAM\CharacterFX\Name.txt"
	{
		auto p = a.find_last_of("\\/");
		if (p != std::string::npos) a = a.substr(p + 1);
		if (a.size() > 4 && Lower(a.substr(a.size() - 4)) == ".txt") a = a.substr(0, a.size() - 4);
		return a;
	}

	std::filesystem::path PresetFolder(const std::string& a_folder)
	{
		return kPresetDir / (a_folder == "CharacterFX" ? "CharacterFX" : "Screen");
	}
	std::string ReadAll(const std::filesystem::path& a_path)
	{
		std::ifstream f(a_path, std::ios::binary);
		if (!f) return {};
		std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
		std::string out;  // drop \r so Flash sees plain \n line breaks
		for (char c : s)
			if (c != '\r') out += c;
		return out;
	}

	// ---------- colour grading through the game's image space ----------
	struct Grade
	{
		bool  on{ false };
		float saturation{ 1.0f }, brightness{ 1.0f }, contrast{ 1.0f }, tint{ 0.0f }, hue{ 30.0f };
	} g_grade;
	struct Dof
	{
		bool  on{ false };
		float strength{ 0.0f }, distance{ 300.0f }, range{ 600.0f };
		float focusX{ -1.0f }, focusY{ -1.0f };  // screen point to autofocus on (ENB); -1 = manual distance
	} g_dof;

	// ---------- focus on the character: camera -> head distance and the head's spot on screen ----------
	template <class M>
	RE::NiCamera* WorldCamera()
	{
		if constexpr (requires { M::WorldRootCamera(); }) return M::WorldRootCamera();
		else return nullptr;
	}
	template <class C>
	bool Project(C* a_cam, const RE::NiPoint3& a_p, float& a_x, float& a_y)
	{
		float z = 0.0f;
		if constexpr (requires { a_cam->GetRuntimeData().worldToCam; a_cam->GetRuntimeData2().port; C::WorldPtToScreenPt3(a_cam->GetRuntimeData().worldToCam, a_cam->GetRuntimeData2().port, a_p, a_x, a_y, z, 1e-5f); })
			return C::WorldPtToScreenPt3(a_cam->GetRuntimeData().worldToCam, a_cam->GetRuntimeData2().port, a_p, a_x, a_y, z, 1e-5f) && z > 0.0f;
		else if constexpr (requires { a_cam->GetRuntimeData().worldToCam; a_cam->GetRuntimeData().port; C::WorldPtToScreenPt3(a_cam->GetRuntimeData().worldToCam, a_cam->GetRuntimeData().port, a_p, a_x, a_y, z, 1e-5f); })
			return C::WorldPtToScreenPt3(a_cam->GetRuntimeData().worldToCam, a_cam->GetRuntimeData().port, a_p, a_x, a_y, z, 1e-5f) && z > 0.0f;
		else if constexpr (requires { a_cam->worldToCam; a_cam->port; C::WorldPtToScreenPt3(a_cam->worldToCam, a_cam->port, a_p, a_x, a_y, z, 1e-5f); })
			return C::WorldPtToScreenPt3(a_cam->worldToCam, a_cam->port, a_p, a_x, a_y, z, 1e-5f) && z > 0.0f;
		else {
			static bool warned = false;
			if (!warned) { SKSE::log::warn("Focus: screen projection not available in this CommonLib build"); warned = true; }
			return false;
		}
	}
	// fills g_dof.distance (game units) and focusX/Y (0..1 from the top left); false if no character / camera
	// the character's head: distance from the camera and spot on screen (0..1 from the top left, -1 if off screen)
	bool HeadScreen(const std::string& a_name, float& a_dist, float& a_x, float& a_y)
	{
		auto* ref = FindTarget(a_name);
		auto* cam = WorldCamera<RE::Main>();
		if (!ref || !cam) return false;
		RE::NiPoint3 head = ref->GetPosition();
		head.z += 110.0f * ref->GetScale();
		if (auto* root = ref->Get3D())
			if (auto* h = root->GetObjectByName(RE::BSFixedString("NPC Head [Head]"))) head = h->world.translate;
		a_dist = cam->world.translate.GetDistance(head);
		float x = -1.0f, y = -1.0f;
		if (Project(cam, head, x, y) && x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f) {
			a_x = x;
			a_y = 1.0f - y;  // the game counts from the bottom, screens from the top
		} else {
			a_x = a_y = -1.0f;
		}
		return true;
	}

	// how far (game units) the body, hair and clothes reach around a bone - small for hands and feet, so the
	// pillar a hand rests on or the floor under the feet stays out of the Pop-out / Backdrop mask
	float BoneReach(const char* a_name)
	{
		const std::string n = Lower(a_name);
		auto has = [&](const char* s) { return n.find(s) != std::string::npos; };
		if (has("root")) return 0.0f;
		if (has("finger") || has("hand") || has("magic") || has("toe") || has("foot")) return 10.0f;
		if (has("head")) return 30.0f;
		if (has("arm")) return 18.0f;
		if (has("thigh") || has("calf") || has("breast") || has("butt") || has("belly")) return 25.0f;
		return 35.0f;
	}
	// nodes that are not part of the body skeleton but hang off it: wings, tails, hair and cloth physics bones,
	// weapons on the back or hip. 0 = leave out.
	float ExtraReach(const char* a_name)
	{
		const std::string n = Lower(a_name);
		auto has = [&](const char* s) { return n.find(s) != std::string::npos; };
		if (n.empty() || has("camera") || has("root") || has("cam3") || has("cam1")) return 0.0f;
		if (has("wing")) return 60.0f;
		if (has("tail")) return 30.0f;
		if (has("weapon") || has("sword") || has("shield") || has("quiver") || has("bow") || has("dagger") || has("axe") ||
			has("mace") || has("staff"))
			return 15.0f;
		return 25.0f;
	}
	// skeleton bones on screen (0..1 from the top left) and the farthest bone's distance - for Pop-out / Backdrop.
	// a_info gets 9 numbers per bone on screen: distance, world x/y/z, reach, parent bone screen x/y, parent distance, body bone (1/0)
	bool SkeletonScreen(const std::string& a_name, std::vector<std::pair<float, float>>& a_pts, float& a_far,
		float* a_refX = nullptr, float* a_refY = nullptr, float* a_refDist = nullptr, std::vector<float>* a_info = nullptr)
	{
		if (a_info) a_info->clear();
		float best = 1e9f;
		auto* ref = FindTarget(a_name);
		auto* cam = WorldCamera<RE::Main>();
		if (!ref || !cam || !ref->Get3D()) return false;
		a_pts.clear();
		a_far = 0.0f;
		int odd = 0;
		std::string oddNames, farExtraName;
		float farExtra = 0.0f;
		std::function<void(RE::NiAVObject*, int, RE::NiAVObject*, RE::NiAVObject*)> walk = [&](RE::NiAVObject* a_o, int a_depth, RE::NiAVObject* a_parent, RE::NiAVObject* a_npc) {
			if (!a_o || a_depth > 64) return;
			const char* nm = a_o->name.c_str();
			RE::NiAVObject* nextParent = a_parent;
			RE::NiAVObject* nextNpc = a_npc;
			const bool npc = nm && std::strncmp(nm, "NPC ", 4) == 0;
			// anything hanging off the skeleton counts too (wings, tails, physics bones), but only nodes, not meshes
			bool extra = !npc && nm && a_parent && a_o->AsNode() && ExtraReach(nm) > 0.0f;
			// a node far away from the body bone it hangs off is not part of the body (helper nodes, odd placements)
			if (extra && a_npc && a_o->world.translate.GetDistance(a_npc->world.translate) > 150.0f) {
				extra = false;
				if (++odd <= 6) oddNames += std::string(oddNames.empty() ? "" : ", ") + nm;
			}
			if (extra && a_npc) {
				const float farD = a_o->world.translate.GetDistance(a_npc->world.translate);
				if (farD > farExtra) { farExtra = farD; farExtraName = std::string(nm) + " (off " + a_npc->name.c_str() + ")"; }
			}
			if (npc || extra) {
				const RE::NiPoint3 w = a_o->world.translate;
				const float        d = cam->world.translate.GetDistance(w);
				const float        reach = npc ? BoneReach(nm) : ExtraReach(nm);
				if (reach > 0.0f) nextParent = a_o;
				if (npc && reach > 0.0f) nextNpc = a_o;
				a_far = (std::max)(a_far, d);
				float x = -1.0f, y = -1.0f;
				if (Project(cam, w, x, y) && x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f) {
					a_pts.emplace_back(x, 1.0f - y);
					if (a_info) {
						float px = x, py = y, pd = d;  // parent bone (the capsule runs from it to this bone)
						// a long jump from the parent (more than a bone's length) gets no tube, only a round patch
						if (a_parent && (npc || w.GetDistance(a_parent->world.translate) < 80.0f)) {
							float qx = -1.0f, qy = -1.0f;
							if (Project(cam, a_parent->world.translate, qx, qy)) {
								px = qx;
								py = qy;
								pd = cam->world.translate.GetDistance(a_parent->world.translate);
							}
						}
						const std::string ln = npc ? Lower(nm) : std::string();
						const bool        foot = npc && (ln.find("toe") != std::string::npos || ln.find("foot") != std::string::npos);
						a_info->insert(a_info->end(), { d, w.x, w.y, w.z, reach, px, 1.0f - py, pd, npc ? (foot ? 2.0f : 1.0f) : 0.0f });
					}
					// the bone nearest the middle of the screen: stand-in for the head when the head is out of the picture
					const float c = (x - 0.5f) * (x - 0.5f) + (0.5f - y) * (0.5f - y);
					if (a_refX && npc && c < best) {
						best = c;
						*a_refX = x;
						*a_refY = 1.0f - y;
						*a_refDist = d;
					}
				}
			}
			if (auto* n = a_o->AsNode())
				for (auto& c : n->GetChildren()) walk(c.get(), a_depth + 1, nextParent, nextNpc);
		};
		walk(ref->Get3D(), 0, nullptr, nullptr);
		if (a_info && odd) SKSE::log::info("Photo: {} nodes left out (too far from the body), e.g. {}", odd, oddNames);
		if (a_info && farExtra > 0.0f) SKSE::log::info("Photo: farthest attached node {:.0f} units from the body: {}", farExtra, farExtraName);
		return !a_pts.empty();
	}

	bool FocusOn(const std::string& a_name)
	{
		if (!HeadScreen(a_name, g_dof.distance, g_dof.focusX, g_dof.focusY)) return false;
		if (g_dof.focusX < 0.0f) {  // head out of the picture: focus on the body part nearest the middle instead
			std::vector<std::pair<float, float>> pts;
			float                                farBone = 0.0f, rx = -1.0f, ry = -1.0f, rd = 0.0f;
			if (SkeletonScreen(a_name, pts, farBone, &rx, &ry, &rd)) {
				g_dof.focusX = rx;
				g_dof.focusY = ry;
				g_dof.distance = rd;
			}
		}
		static std::string lastFocus;
		const std::string  msg = std::format("Focus on {}: distance {:.0f}, screen {:.2f} / {:.2f}", a_name, g_dof.distance, g_dof.focusX, g_dof.focusY);
		if (msg != lastFocus) SKSE::log::info("{}", msg);
		lastFocus = msg;
		return true;
	}
	// writes our depth of field into the image space copy (only if this CommonLib build knows the fields)
	template <class D>
	void PutDof(D& a_d)
	{
		if constexpr (requires { a_d.depthOfField.strength; a_d.depthOfField.distance; a_d.depthOfField.range; }) {
			a_d.depthOfField.strength = g_dof.strength;
			a_d.depthOfField.distance = g_dof.distance;
			a_d.depthOfField.range = g_dof.range;
		} else {
			static bool warned = false;
			if (!warned) { SKSE::log::warn("Depth of field: fields not available in this CommonLib build"); warned = true; }
		}
	}
	RE::ImageSpaceBaseData g_gradeData{};
	RE::ImageSpaceBaseData g_sceneData{};

	void HueToRGB(float h, float& r, float& g, float& b)
	{
		h = std::fmod(std::fmod(h, 360.0f) + 360.0f, 360.0f) / 60.0f;
		const float x = 1.0f - std::fabs(std::fmod(h, 2.0f) - 1.0f);
		r = g = b = 0.0f;
		if (h < 1) { r = 1; g = x; } else if (h < 2) { r = x; g = 1; } else if (h < 3) { g = 1; b = x; }
		else if (h < 4) { g = x; b = 1; } else if (h < 5) { r = x; b = 1; } else { r = 1; b = x; }
	}

	// The image space pointers sit in different places depending on the CommonLib build:
	// directly on the manager, or inside GetRuntimeData(). Pick whichever exists at compile time.
	template <class M>
	decltype(auto) ISMData(M* a_ism)
	{
		if constexpr (requires { a_ism->GetRuntimeData().currentBaseData; a_ism->GetRuntimeData().overrideBaseData; })
			return (a_ism->GetRuntimeData());
		else
			return (*a_ism);
	}

	template <class M>
	void ApplyGradeT(M* a_ism)
	{
		if constexpr (!requires { ISMData(a_ism).currentBaseData; ISMData(a_ism).overrideBaseData; }) {
			static bool warned = false;
			if (!warned) { SKSE::log::warn("Colour grading: image space data not available in this CommonLib build"); warned = true; }
			return;
		} else {
			auto& d = ISMData(a_ism);
			if (!g_grade.on && !g_dof.on) {
				if (d.overrideBaseData == &g_gradeData) d.overrideBaseData = nullptr;
				return;
			}
			// start from the scene's own image space (weather / cell), then change it relative to that
			if (d.currentBaseData && d.currentBaseData != &g_gradeData) g_sceneData = *d.currentBaseData;
			g_gradeData = g_sceneData;
			g_gradeData.cinematic.saturation = g_sceneData.cinematic.saturation * g_grade.saturation;
			g_gradeData.cinematic.brightness = g_sceneData.cinematic.brightness * g_grade.brightness;
			g_gradeData.cinematic.contrast = g_sceneData.cinematic.contrast * g_grade.contrast;
			if (g_grade.tint > 0.0f) {
				float r, g, b;
				HueToRGB(g_grade.hue, r, g, b);
				g_gradeData.tint.amount = g_grade.tint;
				g_gradeData.tint.color.red = r;
				g_gradeData.tint.color.green = g;
				g_gradeData.tint.color.blue = b;
			}
			if (g_dof.on) PutDof(g_gradeData);
			d.overrideBaseData = &g_gradeData;
			static bool once = false;
			if (!once) { once = true; SKSE::log::info("Image space override active (grading / depth of field)"); }
		}
	}

	void ApplyGrade()
	{
		if (auto* ism = RE::ImageSpaceManager::GetSingleton()) ApplyGradeT(ism);
		// ENB ignores the image space, so also scale the ENB preset's own colour parameters
		if (g_grade.on) Enb::Apply(g_grade.saturation, g_grade.brightness, g_grade.contrast);
		else Enb::Restore();
		if (g_dof.on) Enb::ApplyDof(g_dof.strength, g_dof.distance, g_dof.range, g_dof.focusX, g_dof.focusY);
		else Enb::RestoreDof();
	}

	// where the player is: location, else cell, else worldspace ("" if unknown)
	std::string CurrentLocation()
	{
		std::string n;
		if (auto* pc = RE::PlayerCharacter::GetSingleton()) {
			if (auto* loc = pc->GetCurrentLocation(); loc && loc->GetFullName()) n = loc->GetFullName();
			if (n.empty())
				if (auto* cell = pc->GetParentCell(); cell && cell->GetFullName()) n = cell->GetFullName();
			if (n.empty())
				if (auto* ws = pc->GetWorldspace(); ws && ws->GetFullName()) n = ws->GetFullName();
		}
		return n;
	}

	// ---------- Flash helpers ----------
	std::string Arg(const RE::GFxFunctionHandler::Params& p, std::uint32_t i)
	{
		return (i < p.argCount && p.args[i].IsString()) ? std::string(p.args[i].GetString()) : std::string();
	}
	double Num(const RE::GFxFunctionHandler::Params& p, std::uint32_t i, double a_default)
	{
		return (i < p.argCount && p.args[i].IsNumber()) ? p.args[i].GetNumber() : a_default;
	}
	void RetString(RE::GFxFunctionHandler::Params& p, const std::string& s)
	{
		if (p.movie && p.retVal) p.movie->CreateString(p.retVal, s.c_str());
	}

	// ApplyForm(spec, targetName, displayName) -> "ok" or ""
	class ApplyFormFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const std::string spec = Arg(p, 0);
			if (!ApplySpec(spec, Arg(p, 1))) { RetString(p, ""); return; }
			g_lastSpec = spec;
			g_lastName = Arg(p, 2).empty() ? spec : Arg(p, 2);
			Track(spec);
			RetString(p, "ok");
		}
	};
	// Clear(targetName): removes all shaders / art effects from the character
	class ClearFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const std::string t = Arg(p, 0);
			g_applied.clear();
			SKSE::GetTaskInterface()->AddTask([t] {
				if (auto* ref = FindTarget(t))
					if (auto* pl = RE::ProcessLists::GetSingleton()) pl->StopAllMagicEffects(*ref);
			});
			if (p.retVal) p.retVal->SetBoolean(true);
		}
	};
	// FavAdd() -> name added ("" if nothing applied yet, "=" + name if already there)
	class FavAddFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			if (g_lastSpec.empty()) { RetString(p, ""); return; }
			std::error_code ec;
			std::filesystem::create_directories(kFavDir, ec);
			const std::string name = SafeName(g_lastName);
			const auto        path = kFavDir / (name + ".txt");
			if (std::filesystem::exists(path, ec)) { RetString(p, "=" + name); return; }
			std::ofstream f(path, std::ios::trunc);
			f << g_lastSpec << '\n';
			RetString(p, name);
		}
	};
	// FavApplyFile(file, targetName) -> name ("" if the file is missing)
	class FavApplyFileFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const std::string name = StemOf(Arg(p, 0));
			std::ifstream     f(kFavDir / (name + ".txt"));
			std::string       spec;
			if (!f || !std::getline(f, spec)) { RetString(p, ""); return; }
			while (!spec.empty() && (spec.back() == '\r' || spec.back() == ' ')) spec.pop_back();
			ApplySpec(spec, Arg(p, 1));
			g_lastSpec = spec;
			g_lastName = name;
			Track(spec);
			RetString(p, name);
		}
	};
	// FavRemoveFile(file) -> name removed ("" if none)
	class FavRemoveFileFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const std::string name = StemOf(Arg(p, 0));
			std::error_code   ec;
			const bool        ok = std::filesystem::remove(kFavDir / (name + ".txt"), ec);
			RetString(p, ok ? name : std::string());
		}
	};
	// SetGrade(saturation, brightness, contrast, tint, hue): 1 = unchanged, tint 0..1, hue in degrees
	class SetGradeFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			g_grade.on = true;
			g_grade.saturation = static_cast<float>(Num(p, 0, 1.0));
			g_grade.brightness = static_cast<float>(Num(p, 1, 1.0));
			g_grade.contrast = static_cast<float>(Num(p, 2, 1.0));
			g_grade.tint = static_cast<float>(Num(p, 3, 0.0));
			g_grade.hue = static_cast<float>(Num(p, 4, 30.0));
			SKSE::GetTaskInterface()->AddTask([] { ApplyGrade(); });
			if (p.retVal) p.retVal->SetBoolean(true);
		}
	};
	// ResetGrade(): back to the game's own colours
	class ResetGradeFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			g_grade = Grade{};
			SKSE::GetTaskInterface()->AddTask([] { ApplyGrade(); });
			if (p.retVal) p.retVal->SetBoolean(true);
		}
	};
	// PresetSave(folder, name, content) -> saved name ("" on failure). Same name overwrites.
	class PresetSaveFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const std::string name = SafeName(Arg(p, 1));
			const auto        dir = PresetFolder(Arg(p, 0));
			std::error_code   ec;
			std::filesystem::create_directories(dir, ec);
			std::ofstream f(dir / (name + ".txt"), std::ios::trunc | std::ios::binary);
			if (!f) { RetString(p, ""); return; }
			f << Arg(p, 2) << '\n';
			RetString(p, name);
		}
	};
	// PresetRead(folder, file) -> file content ("" if missing)
	class PresetReadFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override { RetString(p, ReadAll(PresetFolder(Arg(p, 0)) / (StemOf(Arg(p, 1)) + ".txt"))); }
	};
	// PresetDelete(folder, file) -> name removed ("" if none)
	class PresetDeleteFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const std::string name = StemOf(Arg(p, 1));
			std::error_code   ec;
			RetString(p, std::filesystem::remove(PresetFolder(Arg(p, 0)) / (name + ".txt"), ec) ? name : std::string());
		}
	};
	// CfxPresetSave(name) -> saved name ("" if no character effects are on)
	class CfxPresetSaveFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			if (g_applied.empty()) { RetString(p, ""); return; }
			const std::string name = SafeName(Arg(p, 0));
			const auto        dir = PresetFolder("CharacterFX");
			std::error_code   ec;
			std::filesystem::create_directories(dir, ec);
			std::ofstream f(dir / (name + ".txt"), std::ios::trunc);
			for (auto& s : g_applied) f << s << '\n';
			RetString(p, f ? name : std::string());
		}
	};
	// CfxPresetLoad(file, targetName) -> name ("" if missing). Replaces the character's current effects.
	class CfxPresetLoadFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const std::string name = StemOf(Arg(p, 0));
			std::ifstream     f(PresetFolder("CharacterFX") / (name + ".txt"));
			if (!f) { RetString(p, ""); return; }
			const std::string t = Arg(p, 1);
			SKSE::GetTaskInterface()->AddTask([t] {
				if (auto* ref = FindTarget(t))
					if (auto* pl = RE::ProcessLists::GetSingleton()) pl->StopAllMagicEffects(*ref);
			});
			g_applied.clear();
			std::string line;
			while (std::getline(f, line)) {
				while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
				if (line.empty()) continue;
				if (ApplySpec(line, t)) Track(line);
			}
			RetString(p, name);
		}
	};
	// TakePhoto(crop) -> file name of the photo about to be saved ("" if unavailable)
	// TakePhoto(crop, targetName) -> file name. Photos are named "Character - Place - date time.png".
	class TakePhotoFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			bool        crop = p.argCount > 0 && p.args[0].IsBool() && p.args[0].GetBool();
			float       rect[4];
			bool        hasRect = false;
			const std::string spec = (p.argCount > 0 && p.args[0].IsString()) ? Arg(p, 0) : std::string();
			if (!spec.empty()) {  // "x0,y0,x1,y1" screen fractions from the Cropping Tools page
				const char* s = spec.c_str();
				int         n = 0;
				for (; n < 4 && *s; ++n) {
					char* e = nullptr;
					rect[n] = std::strtof(s, &e);
					if (e == s) break;
					s = (*e == ',') ? e + 1 : e;
				}
				hasRect = n == 4 && rect[2] > rect[0] && rect[3] > rect[1];
				if (hasRect) SKSE::log::info("Photo: crop window {:.3f},{:.3f} - {:.3f},{:.3f}", rect[0], rect[1], rect[2], rect[3]);
			}
			std::string who = Arg(p, 1);
			if (who == "Screen Archer Menu" || who == "undefined") who.clear();
			{  // photo effects "background,outline,colour,size,sticker" (5th argument, Cropping Tools page)
				int v[5] = { 0, 0, 0, 4, 0 };
				if (p.argCount > 4 && p.args[4].IsString()) {
					const std::string fs = Arg(p, 4);
					const char*       s = fs.c_str();
					for (int i = 0; i < 5 && *s; ++i) {
						char* e = nullptr;
						const long n = std::strtol(s, &e, 10);
						if (e == s) break;
						v[i] = static_cast<int>(n);
						s = (*e == ',') ? e + 1 : e;
					}
				}
				Photo::SetPhotoFx(v[0], v[1], v[2], v[3], v[4] != 0);
			}
			if (p.argCount > 2 && p.args[2].IsBool() && p.args[2].GetBool()) {  // Pop-out Frame
				float dist = 0.0f, hx = -1.0f, hy = -1.0f;
				std::vector<std::pair<float, float>> pts;
				float                                farBone = 0.0f;
				float rx = -1.0f, ry = -1.0f, rd = 0.0f;
				std::vector<float> ptDist;
				const bool head = HeadScreen(Arg(p, 1), dist, hx, hy) && hx >= 0.0f;
				const bool backdrop = p.argCount > 3 && p.args[3].IsBool() && p.args[3].GetBool();
				if (!SkeletonScreen(Arg(p, 1), pts, farBone, &rx, &ry, &rd, &ptDist)) {
					SKSE::log::warn("Photo: character not found on screen - {}", backdrop ? "saving the photo without the backdrop" : "normal photo");
					if (backdrop) Photo::SetPop(-1.0f, -1.0f, 0.0f, 0.0f, {}, true);  // two shots anyway, keep the one without backdrop
				} else {
					if (!head) {  // head out of the picture (close-up of the body): measure from the bone nearest the middle
						hx = rx;
						hy = ry;
						dist = rd;
					}
					SKSE::log::info("Photo: two shots, {} at {:.2f} / {:.2f}, distance {:.0f}, farthest bone {:.0f}, {} bones on screen",
						head ? "head" : "body", hx, hy, dist, farBone, pts.size());
					Photo::SetPop(hx, hy, dist, farBone, std::move(pts), backdrop, std::move(ptDist));
					if (auto* who3 = FindTarget(Arg(p, 1))) {
						Photo::SetPopGround(who3->GetPosition().z);
						Photo::SetPopActor(who3->Get3D());
					}
				}
			}
			RetString(p, Photo::Take(crop, who, CurrentLocation(), hasRect ? rect : nullptr));
		}
	};
	// PhotoPop() -> Pop-out Frame stage (2 = shot A taken, hide the frames and call PhotoPop(1)); PhotoPop(1) takes shot B
	class PhotoPopFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			if (p.argCount > 0 && p.args[0].IsNumber() && p.args[0].GetNumber() > 0.5) Photo::PopShotB();
			if (p.retVal) p.retVal->SetNumber(Photo::PopStage());
		}
	};
	// PhotoCopy() -> extra copy mode (0 off, 1 Full HD, 2 4:5 social); PhotoCopy(n) sets and saves it
	class PhotoCopyFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			if (p.argCount > 0 && p.args[0].IsNumber()) Photo::SetCopyMode(static_cast<int>(p.args[0].GetNumber()));
			if (p.retVal) p.retVal->SetNumber(Photo::CopyMode());
		}
	};
	// SetDof(strength 0..1, focus distance, range) in game units; ResetDof()
	class SetDofFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			g_dof.on = true;
			g_dof.strength = static_cast<float>(Num(p, 0, 0.0));
			g_dof.distance = static_cast<float>(Num(p, 1, 300.0));
			g_dof.range = static_cast<float>(Num(p, 2, 600.0));
			g_dof.focusX = g_dof.focusY = -1.0f;
			SKSE::GetTaskInterface()->AddTask([] { ApplyGrade(); });
			if (p.retVal) p.retVal->SetBoolean(true);
		}
	};
	// FocusChar(targetName, strength 0..1, range): sharp on the character SAM is open on, wherever the camera is
	class FocusCharFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const std::string t = Arg(p, 0);
			const float       str = static_cast<float>(Num(p, 1, 0.6));
			const float       rng = static_cast<float>(Num(p, 2, 600.0));
			SKSE::GetTaskInterface()->AddTask([t, str, rng] {
				g_dof.on = true;
				g_dof.strength = str;
				g_dof.range = rng;
				if (!FocusOn(t)) SKSE::log::warn("Focus: no character or camera found");
				ApplyGrade();
			});
			if (p.retVal) p.retVal->SetBoolean(true);
		}
	};
	// FocusPoint(x, y, strength 0..1, range): x/y 0..1 from the top left. ENB autofocuses on that spot;
	// without ENB the distance comes from the character closest to that spot on screen.
	class FocusPointFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			const float x = static_cast<float>(Num(p, 0, 0.5)), y = static_cast<float>(Num(p, 1, 0.5));
			const float str = static_cast<float>(Num(p, 2, 0.6)), rng = static_cast<float>(Num(p, 3, 600.0));
			SKSE::GetTaskInterface()->AddTask([x, y, str, rng] {
				g_dof.on = true;
				g_dof.strength = str;
				g_dof.range = rng;
				g_dof.focusX = std::clamp(x, 0.0f, 1.0f);
				g_dof.focusY = std::clamp(y, 0.0f, 1.0f);
				if (auto* cam = WorldCamera<RE::Main>()) {
					float best = 0.15f;  // only characters within this much of the click count
					auto  test = [&](RE::Actor* a) {
						if (!a || !a->Is3DLoaded()) return;
						RE::NiPoint3 hp = a->GetPosition();
						hp.z += 90.0f * a->GetScale();
						float sx, sy;
						if (!Project(cam, hp, sx, sy)) return;
						const float d = std::hypot(sx - g_dof.focusX, (1.0f - sy) - g_dof.focusY);
						if (d < best) { best = d; g_dof.distance = cam->world.translate.GetDistance(hp); }
					};
					test(RE::PlayerCharacter::GetSingleton());
					if (auto* pl = RE::ProcessLists::GetSingleton())
						for (auto& h : pl->highActorHandles) test(h.get().get());
				}
				SKSE::log::info("Focus on screen point {:.2f} / {:.2f} (distance {:.0f})", g_dof.focusX, g_dof.focusY, g_dof.distance);
				ApplyGrade();
			});
			if (p.retVal) p.retVal->SetBoolean(true);
		}
	};
	// LocationName() -> where the player is: location, else cell, else worldspace ("" if unknown)
	class LocationNameFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override { RetString(p, CurrentLocation()); }
	};
	// EyeScreen(targetName) -> "x1,y1,x2,y2,sep": both eyes on screen (0..1 from the top left, x1 <= x2) and their
	// distance in screen heights; "" if the eyes are not on screen
	class EyeScreenFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			std::string out;
			auto*       ref = FindTarget(Arg(p, 0));
			auto*       cam = WorldCamera<RE::Main>();
			if (ref && cam) {
				const float  s = ref->GetScale();
				const float  a = ref->GetAngleZ();
				RE::NiPoint3 head = ref->GetPosition();
				head.z += 118.0f * s;
				if (auto* root = ref->Get3D())
					if (auto* h = root->GetObjectByName(RE::BSFixedString("NPC Head [Head]"))) head = h->world.translate;
				// eyes: a little in front of the head bone, about 3.2 units to each side
				const RE::NiPoint3 fwd{ std::sin(a), std::cos(a), 0.0f };
				const RE::NiPoint3 right{ std::cos(a), -std::sin(a), 0.0f };
				const RE::NiPoint3 mid = head + fwd * (7.0f * s);
				const RE::NiPoint3 e1 = mid + right * (3.2f * s), e2 = mid - right * (3.2f * s);
				float x1, y1, x2, y2;
				if (Project(cam, e1, x1, y1) && Project(cam, e2, x2, y2)) {
					y1 = 1.0f - y1;
					y2 = 1.0f - y2;
					if (x1 > x2) { std::swap(x1, x2); std::swap(y1, y2); }
					// for the log only (the menu measures with the real screen shape): gap assuming 16:9
					const float dx = (x2 - x1) * (16.0f / 9.0f), dy = y2 - y1;
					const float sep = std::sqrt(dx * dx + dy * dy);
					if (x1 >= 0.0f && x2 <= 1.0f && y1 >= 0.0f && y1 <= 1.0f && y2 >= 0.0f && y2 <= 1.0f)
						out = std::format("{:.4f},{:.4f},{:.4f},{:.4f},{:.5f}", x1, y1, x2, y2, sep);
				}
				SKSE::log::info("Eyes of {}: {}", Arg(p, 0), out.empty() ? std::string("not visible") : out);
			}
			RetString(p, out);
		}
	};
	class ResetDofFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			g_dof = Dof{};
			SKSE::GetTaskInterface()->AddTask([] { ApplyGrade(); });
			if (p.retVal) p.retVal->SetBoolean(true);
		}
	};
	class VersionFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override { RetString(p, "1.38"); }
	};

	// ---- Take Photo hotkey (Shift+X by default), works on every SAM page while SAM is open ----
	std::atomic<bool> g_learnKey{ false };
	std::string       g_samMenu;  // SAM's menu name, remembered when it opens

	// calls _global.sam.ScreenArcherMenu.prototype.<fn>(arg) in SAM's menu
	void CallSam(const char* a_fn, std::string a_arg)
	{
		SKSE::GetTaskInterface()->AddUITask([fn = std::string(a_fn), arg = std::move(a_arg)] {
			auto* ui = RE::UI::GetSingleton();
			if (!ui || g_samMenu.empty()) return;
			auto menu = ui->GetMenu(RE::BSFixedString(g_samMenu.c_str()));
			if (!menu || !menu->uiMovie) return;
			RE::GFxValue proto;
			if (!menu->uiMovie->GetVariable(&proto, "_global.sam.ScreenArcherMenu.prototype") || !proto.IsObject()) return;
			RE::GFxValue a(arg.c_str());
			proto.Invoke(fn.c_str(), nullptr, &a, 1);
		});
	}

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
			for (auto* e = *a_event; e; e = e->next) {
				if (e->GetEventType() != RE::INPUT_EVENT_TYPE::kButton) continue;
				auto* b = e->AsButtonEvent();
				if (!b || b->GetDevice() != RE::INPUT_DEVICE::kKeyboard) continue;
				const auto key = static_cast<int>(b->GetIDCode());
				int        bit = 0;
				if (key == 0x2A || key == 0x36) bit = 1;       // Shift
				else if (key == 0x1D || key == 0x9D) bit = 2;  // Ctrl
				else if (key == 0x38 || key == 0xB8) bit = 4;  // Alt
				if (bit) {
					if (b->IsPressed()) m_mods |= bit;
					else m_mods &= ~bit;
					continue;
				}
				if (!b->IsDown()) continue;
				auto* ui = RE::UI::GetSingleton();
				if (!ui || g_samMenu.empty() || !ui->IsMenuOpen(RE::BSFixedString(g_samMenu.c_str()))) {
					g_learnKey = false;
					continue;
				}
				if (g_learnKey) {
					g_learnKey = false;
					if (key == 0x01) {  // Esc: keep the old key
						CallSam("FxPhotoKeyDone", "");
						continue;
					}
					Photo::SetHotKey(key, m_mods);
					CallSam("FxPhotoKeyDone", Photo::KeyName());
					continue;
				}
				if (key == Photo::HotKey() && m_mods == Photo::HotMods()) {
					SKSE::log::info("Take Photo hotkey pressed");
					CallSam("FxPhotoHot", "");
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}

	private:
		int m_mods = 0;
	};

	// PhotoKeyLearn() -> current hotkey name; the next key pressed in SAM becomes the new Take Photo hotkey
	class PhotoKeyLearnFn : public RE::GFxFunctionHandler
	{
	public:
		void Call(Params& p) override
		{
			g_learnKey = true;
			RetString(p, Photo::KeyName());
		}
	};

	template <class T>
	void Add(RE::GFxMovieView* a_view, RE::GFxValue* a_obj, const char* a_name)
	{
		RE::GFxValue fn;
		a_view->CreateFunction(&fn, new T());
		a_obj->SetMember(a_name, fn);
	}

	void Inject(RE::GFxMovieView* a_movie)
	{
		RE::GFxValue global;
		if (!a_movie->GetVariable(&global, "_global") || !global.IsObject()) {
			SKSE::log::warn("SAMFx: could not reach _global in SAM's movie");
			return;
		}
		RE::GFxValue obj;
		a_movie->CreateObject(&obj);
		Add<ApplyFormFn>(a_movie, &obj, "ApplyForm");
		Add<ClearFn>(a_movie, &obj, "Clear");
		Add<FavAddFn>(a_movie, &obj, "FavAdd");
		Add<FavApplyFileFn>(a_movie, &obj, "FavApplyFile");
		Add<FavRemoveFileFn>(a_movie, &obj, "FavRemoveFile");
		Add<SetGradeFn>(a_movie, &obj, "SetGrade");
		Add<ResetGradeFn>(a_movie, &obj, "ResetGrade");
		Add<PresetSaveFn>(a_movie, &obj, "PresetSave");
		Add<PresetReadFn>(a_movie, &obj, "PresetRead");
		Add<PresetDeleteFn>(a_movie, &obj, "PresetDelete");
		Add<CfxPresetSaveFn>(a_movie, &obj, "CfxPresetSave");
		Add<CfxPresetLoadFn>(a_movie, &obj, "CfxPresetLoad");
		Add<TakePhotoFn>(a_movie, &obj, "TakePhoto");
		Add<PhotoCopyFn>(a_movie, &obj, "PhotoCopy");
		Add<SetDofFn>(a_movie, &obj, "SetDof");
		Add<ResetDofFn>(a_movie, &obj, "ResetDof");
		Add<FocusCharFn>(a_movie, &obj, "FocusChar");
		Add<EyeScreenFn>(a_movie, &obj, "EyeScreen");
		Add<FocusPointFn>(a_movie, &obj, "FocusPoint");
		Add<LocationNameFn>(a_movie, &obj, "LocationName");
		Add<PhotoPopFn>(a_movie, &obj, "PhotoPop");
		Add<PhotoKeyLearnFn>(a_movie, &obj, "PhotoKeyLearn");
		Add<VersionFn>(a_movie, &obj, "Version");
		global.SetMember("SAMFx", obj);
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
			if (!a_event) return RE::BSEventNotifyControl::kContinue;
			if (!a_event->opening) return RE::BSEventNotifyControl::kContinue;
			auto* ui = RE::UI::GetSingleton();
			if (!ui) return RE::BSEventNotifyControl::kContinue;
			auto menu = ui->GetMenu(a_event->menuName);
			if (!menu || !menu->uiMovie) return RE::BSEventNotifyControl::kContinue;
			auto*       def = menu->uiMovie->GetMovieDef();
			std::string url = (def && def->GetFileURL()) ? def->GetFileURL() : "";
			if (Lower(url).find("screenarcher") != std::string::npos) {
				g_samMenu = a_event->menuName.c_str();
				Inject(menu->uiMovie.get());
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	void SetupLog()
	{
		auto dir = SKSE::log::log_directory();
		if (!dir) return;
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "SAMFx.log").string(), true);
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
	SKSE::log::info("SAMFx 1.38 loaded");
	SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* a_msg) {
		if (a_msg && a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
			if (auto* ui = RE::UI::GetSingleton()) ui->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::Get());
			if (auto* input = RE::BSInputDeviceManager::GetSingleton()) input->AddEventSink(InputSink::Get());
			Photo::Install();
			std::error_code ec;
			std::filesystem::create_directories(kFavDir, ec);
			std::filesystem::create_directories(PresetFolder("Screen"), ec);
			std::filesystem::create_directories(PresetFolder("CharacterFX"), ec);
		}
	});
	return true;
}
