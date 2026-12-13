# More Facemorphs - Tongue Presets (MoreFacemorphsTongue.dll)

Optional SKSE plugin for the More Facemorphs SAM face presets and TongueLab. Built in this repository, released with More Facemorphs.

- Shift+F1 > More Facemorphs > Tongue Presets: pick a tongue preset and a tongue for a character.
- Optional hotkey that cycles the presets.
- (HDT) faces carry a tiny marker (phoneme K at 1-6 %); the plugin applies the matching preset by itself.

Presets are written into TongueLab's own per-character file (Data/SKSE/Plugins/TongueLab/<plugin>_<id>.toml), which TongueLab
re-reads every 2.5 seconds. TongueLab itself is not modified.

License: GPL-3.0. `src/SKSEMenuFramework.h` is from SKSE Menu Framework 3 by QTR-Modding (GPL-3.0),
https://github.com/QTR-Modding/SKSE-Menu-Framework-3
