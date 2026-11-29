#pragma once

// Colour grading under ENB (see enb.cpp). Both do nothing when ENB is not installed.
namespace Enb
{
	// 1 = unchanged. Returns true if ENB took the change.
	bool Apply(float a_saturation, float a_brightness, float a_contrast);
	// Puts the preset's own values back.
	void Restore();
}
