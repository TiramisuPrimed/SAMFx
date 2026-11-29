#pragma once

// Colour grading under ENB (see enb.cpp). Both do nothing when ENB is not installed.
namespace Enb
{
	// 1 = unchanged. Returns true if ENB took the change.
	bool Apply(float a_saturation, float a_brightness, float a_contrast);
	// Puts the preset's own values back.
	void Restore();
	// Depth of field through the ENB preset's own settings (Kitsuune Advanced DoF names).
	bool ApplyDof(float a_strength, float a_distance, float a_range, float a_focusX = -1.0f, float a_focusY = -1.0f);
	void RestoreDof();
}
