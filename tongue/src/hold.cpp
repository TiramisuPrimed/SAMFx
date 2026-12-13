// Hold face (More Facemorphs - Tongue Presets 1.4.0)
//
// Keeps a face set in SAM exactly as it is: no blinking, no wandering eyes, no mood changes by the game, no lip sync,
// and no other mod (Conditional Expressions and the like) changing it, until the face is reset in SAM.
//
// How:
//  * The game builds the face it shows every frame in BSFaceGenAnimationData::KeyframesUpdate: it mixes the values set by
//    SAM / the console / other mods with the game's own blinking, eye movement, mood and lip sync. Mfg Fix replaces that
//    function; this plugin hooks it after Mfg Fix (Microsoft Detours, which chains hooks), lets it run, and then puts the
//    held face over the result for a held character only. The blink and eye-movement timers are also stopped.
//  * Which values are SAM's: a change to a character's face is taken into the held face only while SAM's menu is open and
//    you have just clicked, dragged or pressed a key (within 0.75 s). Changes without your input (other mods, the game)
//    are not taken. A face that becomes empty that way (reset in SAM) is let go.
//  * It also lets go when an OStim scene starts, when the setting is switched off, on the page's button, and on loading.
//  * A model rebuild (putting a tongue on) gives the character new face data with nothing set. The values set before the
//    rebuild are written into the new face data in the next frame (KeepFace), held or not, so the SAM face is not lost.
// Address: AE only (Address Library ID 26598, the same function Mfg Fix replaces). On SE 1.5.97 the feature is off.
#include "pch.h"

#include "hold.h"

#include <array>

#include <windows.h>

#include <detours.h>

namespace Hold
{
	namespace
	{
		constexpr std::uint32_t kMax = 32;
		constexpr long long     kInputWindowMs = 750;

		struct Face
		{
			std::array<float, kMax> e{}, m{}, p{};  // expressions, modifiers, phonemes (0..1)
			bool                    exprOverride{ false };
		};
		struct Keep  // the face set before a model rebuild, written into the new face data afterwards
		{
			RE::FormID                  id{ 0 };
			RE::BSFaceGenAnimationData* fg{ nullptr };
			Face                        face;
			long long                   until{ 0 };
		};
		struct Held
		{
			RE::FormID                  id{ 0 };
			RE::BSFaceGenAnimationData* fg{ nullptr };
			std::string                 name;
			Face                        face;
		};
		struct Seen
		{
			RE::BSFaceGenAnimationData* fg{ nullptr };
			std::uint32_t               epoch{ 0 };
			Face                        face;
		};

		std::mutex        g_mx;  // g_held, g_problem, g_samMenu
		std::vector<Held> g_held;
		std::vector<Keep> g_keep;
		std::string       g_problem;
		std::string       g_samMenu;

		std::atomic<int>           g_count{ 0 };       // g_held.size(), read by the hook without the lock
		std::atomic<bool>          g_enabled{ true };
		std::atomic<bool>          g_installed{ false };
		std::atomic<bool>          g_samOpen{ false };
		std::atomic<long long>     g_lastInput{ -100000 };
		std::atomic<std::uint32_t> g_epoch{ 1 };       // +1 each time SAM opens: what changed while it was closed is not "yours"
		std::atomic<std::uint64_t> g_calls{ 0 };       // face updates seen by the hook (self-check)
		std::atomic<bool>          g_watchQueued{ false };
		std::atomic<int>           g_keepCount{ 0 };    // g_keep.size()
		std::atomic<bool>          g_hookWarned{ false };

		std::unordered_map<RE::FormID, Seen> g_seen;  // game thread only

		long long NowMs()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}
		std::string LowerCopy(std::string s)
		{
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return s;
		}

		// ------------------------------------------------------------ reading and showing faces
		void Copy(const RE::BSFaceGenKeyframeMultiple& a_k, std::array<float, kMax>& a_out)
		{
			const std::uint32_t n = a_k.values ? std::min(a_k.count, kMax) : 0;
			for (std::uint32_t i = 0; i < kMax; ++i) a_out[i] = i < n ? a_k.values[i] : 0.0f;
		}
		Face ReadSet(RE::BSFaceGenAnimationData* a_fg)  // the values SAM, the console and other mods set
		{
			Face                f;
			RE::BSSpinLockGuard lock(a_fg->lock);
			Copy(a_fg->expressionKeyFrame, f.e);
			Copy(a_fg->modifierKeyFrame, f.m);
			Copy(a_fg->phenomeKeyFrame, f.p);
			f.exprOverride = a_fg->exprOverride;
			return f;
		}
		void WriteSet(RE::BSFaceGenAnimationData* a_fg, const Face& a_f)  // put values back as set values (after a rebuild)
		{
			auto put = [](RE::BSFaceGenKeyframeMultiple& k, const std::array<float, kMax>& v) {
				if (!k.values) return;
				const std::uint32_t n = std::min(k.count, kMax);
				for (std::uint32_t i = 0; i < n; ++i) k.values[i] = v[i];
				k.isUpdated = false;
			};
			RE::BSSpinLockGuard lock(a_fg->lock);
			put(a_fg->expressionKeyFrame, a_f.e);
			put(a_fg->modifierKeyFrame, a_f.m);
			put(a_fg->phenomeKeyFrame, a_f.p);
			if (a_f.exprOverride) a_fg->exprOverride = true;
		}
		bool Empty(const Face& a_f)
		{
			for (std::uint32_t i = 0; i < kMax; ++i)
				if (a_f.e[i] > 0.001f || a_f.m[i] > 0.001f || a_f.p[i] > 0.001f) return false;
			return true;
		}
		void Put(RE::BSFaceGenKeyframeMultiple& a_k, const std::array<float, kMax>& a_v, bool a_keepEyeDirection)
		{
			if (!a_k.values) return;
			const std::uint32_t n = std::min(a_k.count, kMax);
			for (std::uint32_t i = 0; i < n; ++i) {
				if (a_keepEyeDirection && i >= 8 && i <= 11) continue;  // LookDown, LookLeft, LookRight, LookUp
				a_k.values[i] = a_v[i];
			}
		}
		void Show(RE::BSFaceGenAnimationData* a_fg, const Face& a_f)  // the held face over what the game just built
		{
			// eye direction stays the game's (head tracking) unless the face itself sets where the eyes look
			const bool looks = a_f.m[8] > 0.001f || a_f.m[9] > 0.001f || a_f.m[10] > 0.001f || a_f.m[11] > 0.001f;
			RE::BSSpinLockGuard lock(a_fg->lock);
			Put(a_fg->expression3, a_f.e, false);
			Put(a_fg->modifier3, a_f.m, !looks);
			Put(a_fg->phoneme3, a_f.p, false);
		}
		void Freeze(RE::BSFaceGenAnimationData* a_fg)  // no blink and no random eye movement
		{
			a_fg->eyesBlinkingStage = RE::BSFaceGenAnimationData::EyesBlinkingStage::BlinkDelay;
			a_fg->eyesBlinkingTimer = 600.0f;
			a_fg->eyesOffsetTimer = 600.0f;
			a_fg->eyesHeadingOffset = 0.0f;
			a_fg->eyesPitchOffset = 0.0f;
		}
		void Unfreeze(RE::BSFaceGenAnimationData* a_fg)  // blinking and eye movement start again
		{
			a_fg->eyesBlinkingTimer = 0.4f;
			a_fg->eyesOffsetTimer = 0.4f;
		}

		// ------------------------------------------------------------ the hook
		using Update_t = bool (*)(RE::BSFaceGenAnimationData*, float, bool);
		Update_t g_update{ nullptr };

		bool HookedUpdate(RE::BSFaceGenAnimationData* a_fg, float a_timeDelta, bool a_updateBlinking)
		{
			g_calls.fetch_add(1, std::memory_order_relaxed);
			if (g_count.load(std::memory_order_acquire) == 0 || !a_fg) return g_update(a_fg, a_timeDelta, a_updateBlinking);
			Face face;
			bool held = false;
			{
				std::lock_guard lk(g_mx);
				for (const auto& h : g_held) {
					if (h.fg == a_fg) {
						face = h.face;
						held = true;
						break;
					}
				}
			}
			if (held) Freeze(a_fg);
			const bool result = g_update(a_fg, a_timeDelta, a_updateBlinking);
			if (held) Show(a_fg, face);
			return result;
		}

		// ------------------------------------------------------------ holding and letting go (game thread)
		RE::BSFaceGenAnimationData* FaceOf(RE::FormID a_id)
		{
			auto* a = RE::TESForm::LookupByID<RE::Actor>(a_id);
			return (a && a->Is3DLoaded()) ? a->GetFaceGenAnimationData() : nullptr;
		}

		void LetGo(RE::FormID a_id, const char* a_why)
		{
			std::string name;
			bool        found = false;
			{
				std::lock_guard lk(g_mx);
				for (auto it = g_held.begin(); it != g_held.end(); ++it) {
					if (it->id != a_id) continue;
					name = it->name;
					g_held.erase(it);
					found = true;
					break;
				}
				g_count.store(static_cast<int>(g_held.size()), std::memory_order_release);
			}
			if (!found) return;
			if (auto* fg = FaceOf(a_id)) Unfreeze(fg);
			logs::info("hold face: {} let go ({})", name, a_why);
		}

		// a change to the values set on a character: taken into the held face only if it came from you in SAM
		void Look(RE::Actor* a_actor, bool a_yours)
		{
			auto* fg = a_actor ? a_actor->GetFaceGenAnimationData() : nullptr;
			if (!fg) return;
			const Face          now = ReadSet(fg);
			const auto          id = a_actor->GetFormID();
			const std::uint32_t epoch = g_epoch.load();
			auto&               seen = g_seen[id];
			if (seen.fg != fg || seen.epoch != epoch) {  // first look (or SAM was reopened): only remember
				seen = { fg, epoch, now };
				return;
			}
			std::array<bool, kMax * 3> changed{};
			bool                       any = false;
			for (std::uint32_t i = 0; i < kMax; ++i) {
				changed[i] = std::fabs(now.e[i] - seen.face.e[i]) > 0.0005f;
				changed[kMax + i] = std::fabs(now.m[i] - seen.face.m[i]) > 0.0005f;
				changed[2 * kMax + i] = std::fabs(now.p[i] - seen.face.p[i]) > 0.0005f;
				any = any || changed[i] || changed[kMax + i] || changed[2 * kMax + i];
			}
			seen.face = now;
			if (!any || !a_yours) return;  // nothing changed, or it changed without you touching SAM: not taken

			bool        release = false;
			bool        started = false;
			std::string name;
			{
				std::lock_guard lk(g_mx);
				auto            it = std::find_if(g_held.begin(), g_held.end(), [&](const Held& h) { return h.id == id; });
				if (it == g_held.end()) {
					if (Empty(now)) return;
					name = a_actor->GetDisplayFullName() ? a_actor->GetDisplayFullName() : "?";
					g_held.push_back({ id, fg, name, now });  // a new face set in SAM: hold all of it
					started = true;
				} else {
					it->fg = fg;
					for (std::uint32_t i = 0; i < kMax; ++i) {  // only what you changed; what other mods did meanwhile stays out
						if (changed[i]) it->face.e[i] = now.e[i];
						if (changed[kMax + i]) it->face.m[i] = now.m[i];
						if (changed[2 * kMax + i]) it->face.p[i] = now.p[i];
					}
					release = Empty(it->face) || Empty(now);  // reset in SAM: every value it sets is 0 now
				}
				g_count.store(static_cast<int>(g_held.size()), std::memory_order_release);
			}
			if (started) logs::info("hold face: {} held (face set in SAM)", name);
			if (release) LetGo(id, "face reset in SAM");
		}

		void Watch()  // game thread, every frame while SAM is open
		{
			if (!g_enabled.load() || !g_installed.load()) return;
			const bool yours = NowMs() - g_lastInput.load() < kInputWindowMs;
			std::vector<RE::Actor*> who;
			if (auto* player = RE::PlayerCharacter::GetSingleton()) who.push_back(player);
			if (auto ref = RE::Console::GetSelectedRef()) {
				if (auto* a = ref->As<RE::Actor>()) who.push_back(a);
			}
			if (auto* pick = RE::CrosshairPickData::GetSingleton()) {
				if (auto ref = pick->GetActiveTarget().get()) {
					if (auto* a = ref->As<RE::Actor>()) who.push_back(a);
				}
			}
			std::sort(who.begin(), who.end());
			who.erase(std::unique(who.begin(), who.end()), who.end());
			for (auto* a : who) {
				if (a->Is3DLoaded()) Look(a, yours);
			}
			if (g_seen.size() > 256) g_seen.clear();
		}

		// every frame while a face is held or kept through a rebuild: follow new face data at once (a model rebuild makes new face
		// data with nothing set; without this the face would show the game's own face until the next 250 ms tick)
		void Rebind()
		{
			const long long now = NowMs();
			std::vector<Keep> keeps;
			std::vector<Held> held;
			{
				std::lock_guard lk(g_mx);
				keeps = g_keep;
				held = g_held;
			}
			for (auto& k : keeps) {
				auto* fg = FaceOf(k.id);
				if (fg && fg != k.fg) {
					WriteSet(fg, k.face);
					g_seen[k.id] = { fg, g_epoch.load(), k.face };
					k.until = 0;  // done
					logs::info("hold face: the model was rebuilt, the face set before it was put back");
				}
			}
			for (const auto& h : held) {
				auto* fg = FaceOf(h.id);
				if (!fg || fg == h.fg) continue;
				WriteSet(fg, h.face);  // the new face data starts with the held face set (so a reset in SAM is seen as one)
				g_seen[h.id] = { fg, g_epoch.load(), h.face };
				std::lock_guard lk(g_mx);
				for (auto& x : g_held)
					if (x.id == h.id) x.fg = fg;
			}
			std::lock_guard lk(g_mx);
			std::erase_if(g_keep, [&](const Keep& k) {
				if (k.until <= now) return true;
				for (const auto& d : keeps)
					if (d.id == k.id && d.until == 0) return true;
				return false;
			});
			g_keepCount.store(static_cast<int>(g_keep.size()));
		}

		// ------------------------------------------------------------ listeners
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
				const std::string name = a_event->menuName.c_str();
				if (a_event->opening) {
					auto* ui = RE::UI::GetSingleton();
					auto  menu = ui ? ui->GetMenu(a_event->menuName) : nullptr;
					if (!menu || !menu->uiMovie) return RE::BSEventNotifyControl::kContinue;
					auto*             def = menu->uiMovie->GetMovieDef();
					const std::string url = (def && def->GetFileURL()) ? def->GetFileURL() : "";
					if (LowerCopy(url).find("screenarcher") != std::string::npos) {
						{
							std::lock_guard lk(g_mx);
							g_samMenu = name;
						}
						g_epoch.fetch_add(1);
						g_samOpen.store(true);
					}
				} else {
					std::lock_guard lk(g_mx);
					if (!g_samMenu.empty() && name == g_samMenu) g_samOpen.store(false);
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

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
				if (!a_event || !g_samOpen.load()) return RE::BSEventNotifyControl::kContinue;
				for (auto* e = *a_event; e; e = e->next) {
					switch (e->GetEventType()) {
					case RE::INPUT_EVENT_TYPE::kButton:
						if (auto* b = e->AsButtonEvent()) {
							if (b->GetDevice() == RE::INPUT_DEVICE::kMouse && b->GetIDCode() == 0) m_mouseDown = b->IsPressed();
							if (b->IsPressed()) g_lastInput.store(NowMs());
						}
						break;
					case RE::INPUT_EVENT_TYPE::kMouseMove:
						if (m_mouseDown) g_lastInput.store(NowMs());  // dragging a slider
						break;
					case RE::INPUT_EVENT_TYPE::kThumbstick:
						g_lastInput.store(NowMs());
						break;
					default:
						break;
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}

		private:
			bool m_mouseDown{ false };
		};

		class ModSink : public RE::BSTEventSink<SKSE::ModCallbackEvent>
		{
		public:
			static ModSink* Get()
			{
				static ModSink s;
				return &s;
			}
			RE::BSEventNotifyControl ProcessEvent(const SKSE::ModCallbackEvent* a_event, RE::BSTEventSource<SKSE::ModCallbackEvent>*) override
			{
				if (!a_event || g_count.load() == 0) return RE::BSEventNotifyControl::kContinue;
				const std::string n = LowerCopy(a_event->eventName.c_str() ? a_event->eventName.c_str() : "");
				if (n.find("ostim") != std::string::npos && n.find("start") != std::string::npos)
					SKSE::GetTaskInterface()->AddTask([] { LetGoAll("an OStim scene started"); });
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		void StartWatcher()
		{
			std::thread([] {
				for (;;) {
					std::this_thread::sleep_for(std::chrono::milliseconds(8));
					const bool sam = g_samOpen.load() && g_enabled.load();
					const bool follow = g_count.load() > 0 || g_keepCount.load() > 0;
					if (!sam && !follow) continue;
					if (g_watchQueued.exchange(true)) continue;  // one check per frame at most
					SKSE::GetTaskInterface()->AddTask([] {
						g_watchQueued.store(false);
						if (g_count.load() > 0 || g_keepCount.load() > 0) Rebind();
						if (g_samOpen.load() && g_enabled.load()) Watch();
					});
				}
			}).detach();
		}
	}

	void Install()
	{
		if (!REL::Module::IsAE()) {
			std::lock_guard lk(g_mx);
			g_problem = "Hold face needs Skyrim AE (1.6 or newer); it is off on this game version.";
			logs::warn("hold face: off (needs Skyrim AE 1.6+)");
			return;
		}
		g_update = reinterpret_cast<Update_t>(REL::ID(26598).address());
		const auto* b = reinterpret_cast<const std::uint8_t*>(g_update);
		const bool  hooked = b[0] == 0xE9 || (b[0] == 0xFF && b[1] == 0x25);
		logs::info("hold face: face update starts with {:02X} {:02X} {:02X} {:02X} {:02X}{}", b[0], b[1], b[2], b[3], b[4],
			hooked ? " (already replaced by another plugin, e.g. Mfg Fix; Hold face runs after it)" : "");

		LONG err = DetourTransactionBegin();
		if (err == NO_ERROR) err = DetourUpdateThread(GetCurrentThread());
		if (err == NO_ERROR) err = DetourAttach(reinterpret_cast<PVOID*>(&g_update), reinterpret_cast<PVOID>(&HookedUpdate));
		if (err == NO_ERROR) {
			err = DetourTransactionCommit();
		} else {
			DetourTransactionAbort();
		}
		if (err != NO_ERROR) {
			std::lock_guard lk(g_mx);
			g_problem = std::format("Hold face could not hook the face update (error {}); it is off.", err);
			logs::warn("hold face: hook failed, error {}", err);
			return;
		}
		g_installed.store(true);
		if (auto* ui = RE::UI::GetSingleton()) ui->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::Get());
		if (auto* input = RE::BSInputDeviceManager::GetSingleton()) input->AddEventSink(InputSink::Get());
		if (auto* mods = SKSE::GetModCallbackEventSource()) mods->AddEventSink(ModSink::Get());
		StartWatcher();
		logs::info("hold face: ready");
	}

	void KeepFace(RE::Actor* a_actor)
	{
		auto* fg = a_actor ? a_actor->GetFaceGenAnimationData() : nullptr;
		if (!fg) return;
		const Face f = ReadSet(fg);
		if (Empty(f)) return;
		std::lock_guard lk(g_mx);
		std::erase_if(g_keep, [&](const Keep& k) { return k.id == a_actor->GetFormID(); });
		g_keep.push_back({ a_actor->GetFormID(), fg, f, NowMs() + 3000 });
		g_keepCount.store(static_cast<int>(g_keep.size()));
	}

	void SetEnabled(bool a_on)
	{
		if (g_enabled.exchange(a_on) == a_on) return;
		if (!a_on) SKSE::GetTaskInterface()->AddTask([] { LetGoAll("Hold face switched off"); });
	}

	void LetGoAll(const char* a_why)
	{
		std::vector<RE::FormID> ids;
		{
			std::lock_guard lk(g_mx);
			for (const auto& h : g_held) ids.push_back(h.id);
		}
		for (auto id : ids) LetGo(id, a_why);
	}

	void Forget()
	{
		{
			std::lock_guard lk(g_mx);
			g_held.clear();
			g_count.store(0, std::memory_order_release);
		}
		g_seen.clear();
	}

	void Tick()
	{
		if (!g_installed.load()) return;
		// a held character unloaded: let go (new face data after a rebuild is followed every frame by Rebind)
		std::vector<RE::FormID> ids;
		{
			std::lock_guard lk(g_mx);
			for (const auto& h : g_held) ids.push_back(h.id);
		}
		for (auto id : ids) {
			if (!FaceOf(id)) LetGo(id, "not loaded any more");
		}
		// self-check: a face is held but the hook never runs (another plugin replaced the face update after this one)
		static std::uint64_t lastCalls = 0;
		static int           still = 0;
		static bool          warned = false;
		const auto           calls = g_calls.load();
		auto*                ui = RE::UI::GetSingleton();
		const bool           paused = ui && ui->GameIsPaused();  // a paused game (a menu) updates no faces: not a problem
		if (g_count.load() > 0 && calls == lastCalls && !paused) {
			if (++still == 20 && !warned) {
				warned = true;
				g_hookWarned.store(true);
				std::lock_guard lk(g_mx);
				g_problem = "Hold face is not reaching the face update (another mod replaces it after this plugin).";
				logs::warn("hold face: the face update hook is not being called");
			}
		} else if (calls != lastCalls) {
			still = 0;
			if (g_hookWarned.exchange(false)) {
				warned = false;
				std::lock_guard lk(g_mx);
				g_problem.clear();
				logs::info("hold face: the face update hook runs again");
			}
		}
		lastCalls = calls;
	}

	Status GetStatus()
	{
		Status          s;
		std::lock_guard lk(g_mx);
		s.available = g_installed.load();
		s.problem = g_problem;
		for (const auto& h : g_held) s.held.push_back(h.name);
		return s;
	}
}
