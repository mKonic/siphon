-- siphon -- a fast download manager with a Chrome bridge.
-- Generate: premake5 gmake && make -C build -j$(nproc) config=release

-- The build number and version name are generated into a header rather than
-- passed as -D defines, because a define changes every project's command line
-- on every commit and that is a full rebuild each time. The script rewrites the
-- header only when its contents actually change, so an unchanged HEAD costs
-- nothing. Generated here at project-generation time *and* as a prebuild step,
-- so a plain `make` after a commit still picks up the new number.
local version_header = "proto/siphon_version.h"
os.execute("./scripts/version.sh header " .. version_header)

local function refresh_version()
    prebuildcommands { '"%{wks.location}/../scripts/version.sh" header "%{wks.location}/../' .. version_header .. '"' }
end

workspace "Siphon"
    configurations { "Debug", "Release" }
    architecture "x86_64"
    location "build"
    startproject "siphond"

    language "C++"
    cppdialect "C++23"
    multiprocessorcompile "On"

    targetdir "bin/%{cfg.buildcfg}"
    objdir "obj/%{cfg.buildcfg}/%{prj.name}"

    includedirs { ".", "vendor/json" }

    filter "action:gmake*"
        buildoptions { "-Wall", "-Wextra", "-Wno-unused-parameter" }

    filter "configurations:Debug"
        defines { "SIPHON_DEBUG" }
        symbols "On"
        optimize "Off"

    filter "configurations:Release"
        defines { "NDEBUG" }
        optimize "Speed"
        symbols "On"          -- keep frame pointers and line info; a download
                              -- manager that crashes on someone else's server
                              -- is useless without a usable backtrace
    filter {}

-- Platform halves.
--
-- Every file whose behaviour the operating system has an opinion about exists
-- twice, as `<name>_posix.cpp` and `<name>_win32.cpp`, behind one shared header.
-- The rule is enforced here rather than by discipline: both are matched by the
-- `**` globs above, and exactly one is excluded per system, so a file that ends
-- up in the wrong half fails to build instead of quietly doing nothing.
--
-- Adding a pair means adding no build rules at all -- the suffix is the whole
-- registration. See design/porting-windows.md.
local function platform_halves()
    filter "system:windows"
        removefiles { "**_posix.cpp" }
    filter "not system:windows"
        removefiles { "**_win32.cpp" }
    filter {}
end

-- The engine. Everything that knows how to move bytes lives here and nothing
-- here knows what a UI or a browser is -- the daemon, the CLI and the later GUI
-- are all clients of this, which is what lets downloads outlive any of them.
project "siphon-core"
    kind "StaticLib"
    files { "core/**.h", "core/**.cpp", "proto/**.h" }
    platform_halves()
    refresh_version()

-- The daemon. Owns the engine and the unix socket; started on demand by
-- systemd socket activation, so no client ever has to say "please launch the
-- app first".
project "siphond"
    kind "ConsoleApp"
    files { "daemon/**.h", "daemon/**.cpp" }
    platform_halves()
    links { "siphon-core", "curl", "pthread" }
    refresh_version()

-- The native messaging host. Deliberately links neither the engine nor curl:
-- it reads a frame from Chrome on stdin and writes the same bytes to the
-- daemon's socket. Its own binary rather than a mode flag on siphond, because
-- the predecessor detected native-messaging mode by fstat-ing stdin for a FIFO
-- and that is a coin flip. A binary that can only relay cannot start a GUI by
-- accident.
project "siphon-host"
    kind "ConsoleApp"
    files { "host/**.h", "host/**.cpp" }
    platform_halves()
    -- siphon-core is a static library, so this pulls in the handful of objects
    -- the relay actually uses (ipc, platform, log) and nothing else. curl is
    -- deliberately absent from this link line and should stay absent -- if it
    -- ever becomes necessary here, something that belongs in the daemon has
    -- leaked into the relay.
    links { "siphon-core", "pthread" }
    refresh_version()

project "siphon-cli"
    kind "ConsoleApp"
    targetname "siphon"
    files { "cli/**.h", "cli/**.cpp" }
    platform_halves()
    links { "siphon-core", "curl", "pthread" }
    refresh_version()

-- The desktop app. A client of the same socket as everything else -- it adds
-- nothing to siphond and cannot, which is why it can be closed while downloads
-- keep running.
--
-- Qt6 is found with pkg-config rather than hardcoded paths: Qt moves between
-- /usr/lib/qt6 and /usr/lib64/qt6 across distributions and a wrong guess fails
-- at link time with an error that names nothing useful.
local qt = {}
do
    local function pkg(what)
        local out = os.outputof("pkg-config " .. what .. " Qt6Widgets Qt6DBus Qt6Network 2>/dev/null")
        return out or ""
    end
    qt.found = os.outputof("pkg-config --exists Qt6Widgets Qt6DBus Qt6Network && echo yes") == "yes"
    qt.cflags = pkg("--cflags")
    qt.libs = pkg("--libs")
end

if not qt.found then
    print("note: Qt6Widgets/Qt6DBus not found -- skipping the siphon-gui project")
else
project "siphon-gui"
    kind "WindowedApp"
    files { "gui/**.h", "gui/**.cpp" }
    links { "siphon-core", "curl", "pthread" }

    -- Generated by scripts/moc.sh into the workspace's build dir and #included
    -- by the matching .cpp, so nothing here has to list them.
    prebuildcommands { '"%{wks.location}/../scripts/moc.sh" "%{wks.location}/moc"' }
    includedirs { "build/moc" }

    buildoptions { qt.cflags }
    linkoptions { qt.libs }
    -- Qt6 exports its type_info symbols with protected visibility, which a -fPIE
    -- object cannot copy-relocate against. The link fails with "copy relocation
    -- against non-copyable protected symbol _ZTI7QObject", which names neither
    -- Qt nor the flag that fixes it.
    pic "On"
    -- Qt's generated meta-object code declares parameters it does not use, and
    -- there is nothing to do about that in code that is not written by hand.
    filter "action:gmake*"
        buildoptions { "-Wno-unused-parameter" }
    filter {}
    refresh_version()
end

-- Unit and integration tests. These carry the weight of the suite; the few
-- end-to-end runs against a real Chrome prove only what a real Chrome can.
project "siphon-tests"
    kind "ConsoleApp"
    -- The daemon's guts are compiled in rather than linked from an executable:
    -- the request surface and the task table are the most valuable things here
    -- to test and the least valuable things to need a running socket for. Only
    -- the entry point (daemon/main.cpp) stays out, which is the whole reason
    -- this cannot just link siphond.
    files { "tests/**.h", "tests/**.cpp", "daemon/session.cpp", "daemon/manager.cpp" }
    platform_halves()
    -- zlib is for the test server only: it has to be able to gzip a *range*
    -- response, which is the fault that makes byte offsets stop meaning file
    -- offsets. The engine never compresses anything.
    links { "siphon-core", "curl", "z", "pthread" }
    refresh_version()
