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
