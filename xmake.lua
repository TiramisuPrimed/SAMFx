-- include subprojects
includes("lib/commonlibsse-ng")

-- set project constants
set_project("SAMFx")
set_version("1.12.0")
set_license("GPL-3.0")
set_languages("c++23")
set_warnings("allextra")

-- add common rules
add_rules("mode.debug", "mode.releasedbg")
add_rules("plugin.vsxmake.autoupdate")

-- Microsoft Detours (MIT): used by MoreFacemorphsTongue's "Hold face" to hook the game's face update after Mfg Fix
add_requires("microsoft-detours")

-- define targets
target("SAMFx")
    add_rules("commonlibsse-ng.plugin", {
        name = "SAMFx",
        author = "TiramisuPrimed",
        description = "Helper plugin for the Screen Archery add-on for Screen Archer Menu"
    })

    -- add src files
    add_files("src/**.cpp")
    add_headerfiles("src/**.h")
    add_includedirs("src")
    set_pcxxheader("src/pch.h")

-- More Facemorphs - Tongue Presets: a separate, optional plugin.
-- Built here so it uses the same setup, but released with More Facemorphs, not with the add-on.
target("MoreFacemorphsTongue")
    set_version("1.5.0")
    add_rules("commonlibsse-ng.plugin", {
        name = "MoreFacemorphsTongue",
        author = "TiramisuPrimed",
        description = "Tongue presets for More Facemorphs and TongueLab"
    })

    add_files("tongue/src/**.cpp")
    add_headerfiles("tongue/src/**.h")
    add_includedirs("tongue/src")
    set_pcxxheader("tongue/src/pch.h")
    add_packages("microsoft-detours")
