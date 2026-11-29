#pragma once
#include <string>

// Take Photo (see photo.cpp)
namespace Photo
{
	// Hooks the game's frame presentation. Call once the renderer exists (kDataLoaded).
	void Install();
	// Captures the next frame as a PNG. Returns the file name, or "" if capturing is unavailable.
	std::string Take(bool a_crop);
}
