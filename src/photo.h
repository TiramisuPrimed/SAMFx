#pragma once
#include <utility>
#include <vector>
#include <string>

// Take Photo (see photo.cpp)
namespace Photo
{
	// Hooks the game's frame presentation. Call once the renderer exists (kDataLoaded).
	void Install();
	// Captures the next frame as a PNG named "Character - Place - date time.png" (parts left out when empty).
	// Returns the file name, or "" if capturing is unavailable.
	// a_rect: exact crop window x0,y0,x1,y1 as screen fractions (nullptr = none; then a_crop trims solid mattes)
	std::string Take(bool a_crop, const std::string& a_character, const std::string& a_place, const float* a_rect = nullptr);
	// Extra smaller copy next to each photo: 0 off, 1 Full HD (1920 wide), 2 4:5 for social media (1080x1350).
	// Saved in Data\SAM\SAMFx.ini.
	void SetCopyMode(int a_mode);
	int  CopyMode();
	// Take Photo hotkey (works on every SAM page): DirectInput key code + modifiers (1 Shift, 2 Ctrl, 4 Alt).
	// Default Shift+X, saved in Data\SAM\SAMFx.ini.
	int         HotKey();
	int         HotMods();
	void        SetHotKey(int a_key, int a_mods);
	std::string KeyName();  // e.g. "Shift+X"
	// Pop-out Frame: call SetPop (head on screen 0..1 from the top left, distance) right before Take.
	// Take then grabs shot A + depth; PopStage() becomes 2; the menu hides its frames and calls PopShotB().
	// a_preferB: if the character can't be found, save the second shot (Backdrop) instead of the first (Pop-out)
	void SetPop(float a_x, float a_y, float a_dist, float a_far, std::vector<std::pair<float, float>> a_pts, bool a_preferB,
		std::vector<float> a_ptDist = {});
	// height (world Z) of the ground under the character: the floor below it stays out of the Pop-out. Call after SetPop.
	void SetPopGround(float a_z);
	// the character's 3D (RE::NiAVObject*): hidden for one extra frame to measure exactly where she is. Call after SetPop.
	void SetPopActor(void* a_3d);
	// photo effects for the next photo, in this order: background look (0-5), outline (0-3), outline colour (0-9),
	// outline size (1-10), sticker (0/1), rim light (0 off, 1 left, 2 right, 3 both sides, 4 top), rim colour (0-9),
	// rim width (1-10), colour splash (0 off, 1-8 red..pink), double exposure (0 off, 1 light, 2 dark),
	// shadow / reflection (0 off, 1 shadow, 2 reflection, 3 both)
	void SetPhotoFx(const int* a_v, int a_n);
	int  PopStage();
	void PopShotB();
	void SetPopDepth(int a_units);
}
