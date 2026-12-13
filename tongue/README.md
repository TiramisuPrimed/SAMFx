# More Facemorphs - Tongue Presets (MoreFacemorphsTongue.dll)

Optional SKSE plugin for the More Facemorphs SAM face presets and TongueLab. Built in this repository, released with More Facemorphs.

- Shift+F1 > More Facemorphs > Tongue Presets: pick a tongue preset and a tongue for a character.
- Optional hotkey that cycles the presets.
- (HDT) faces carry a tiny marker (phoneme K at 1-14 %, I at 1-10 %); the plugin applies the matching preset by itself.
- Hold face (`src/hold.cpp`, AE only): a face set in SAM stays exactly as it is until it is reset in SAM. It hooks
  `BSFaceGenAnimationData::KeyframesUpdate` (Address Library ID 26598, the function Mfg Fix replaces) with Microsoft Detours,
  which chains after Mfg Fix, and puts the held face over the game's result for held characters only.

Presets are written into TongueLab's own per-character file (Data/SKSE/Plugins/TongueLab/<plugin>_<id>.toml), which TongueLab
re-reads every 2.5 seconds. TongueLab itself is not modified.

License: GPL-3.0. `src/SKSEMenuFramework.h` is from SKSE Menu Framework 3 by QTR-Modding (GPL-3.0),
https://github.com/QTR-Modding/SKSE-Menu-Framework-3. Microsoft Detours (MIT) is pulled in by xmake.
