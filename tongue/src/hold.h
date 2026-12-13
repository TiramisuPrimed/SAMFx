#pragma once
// Hold face: keeps a face set in SAM exactly as it is until it is reset in SAM.
// See hold.cpp for how it works.
#include <string>

namespace RE
{
	class Actor;
}
#include <vector>

namespace Hold
{
	void Install();                     // at kDataLoaded: the face update hook, the menu / input / mod event listeners
	void SetEnabled(bool a_on);         // from the setting; switching it off lets go of every held face
	void Tick();                        // every 250 ms on the game thread
	void LetGoAll(const char* a_why);   // game thread
	void Forget();                      // a save is loaded or a new game starts (game thread)
	void KeepFace(RE::Actor* a_actor);  // just before a model rebuild: the face set now is put back into the new face data (game thread)

	struct Status
	{
		bool                     available{ false };
		std::string              problem;
		std::vector<std::string> held;  // names of the characters whose face is held now
	};
	Status GetStatus();                 // any thread
}
