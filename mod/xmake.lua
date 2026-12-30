add_rules("mode.debug", "mode.release")
if is_host("linux") then
    toolchain("xwin-clang-cl")
        set_kind("standalone")
        set_toolset("cc", "clang-cl")
        set_toolset("cxx", "clang-cl")
        set_toolset("ld", "lld-link")
        set_toolset("sh", "lld-link")
        set_toolset("ar", "llvm-lib")
        on_check(function (toolchain)
            import("lib.detect.find_program")
            local xwin = os.getenv("XWIN_DIR") or path.join(os.getenv("HOME"), ".xwin")
            return os.isdir(path.join(xwin, "crt"))
                and find_program("clang-cl") ~= nil
                and find_program("lld-link") ~= nil
        end)
        on_load(function (toolchain)
            local xwin = os.getenv("XWIN_DIR") or path.join(os.getenv("HOME"), ".xwin")
            local cflags = {
                "--target=x86_64-pc-windows-msvc",
                "-Wno-msvc-not-found",
                "-imsvc" .. path.join(xwin, "crt", "include"),
                "-imsvc" .. path.join(xwin, "sdk", "include", "ucrt"),
                "-imsvc" .. path.join(xwin, "sdk", "include", "um"),
                "-imsvc" .. path.join(xwin, "sdk", "include", "shared"),
                "-imsvc" .. path.join(xwin, "sdk", "include", "winrt"),
            }
            local ldflags = {
                "/MACHINE:X64",
                "/LIBPATH:" .. path.join(xwin, "crt", "lib", "x64"),
                "/LIBPATH:" .. path.join(xwin, "sdk", "lib", "ucrt", "x64"),
                "/LIBPATH:" .. path.join(xwin, "sdk", "lib", "um", "x64"),
            }
            toolchain:add("cxflags", cflags)
            toolchain:add("ldflags", ldflags)
            toolchain:add("shflags", ldflags)
        end)
    toolchain_end()
end

if not has_config("vs_runtime") then
    set_runtimes("MD")
end

-- ============================================================================
-- Custom Rule: ABI Guard + Incremental HLSL -> build/generated/dxil/ Compilation
-- ============================================================================
rule("bedrocklod.dxil")
    before_build(function (target)
        local mod_dir      = os.projectdir()
        local repo_dir     = path.directory(mod_dir)
        local shader_dir   = path.join(mod_dir, "shaders")
        local out_dxil_dir = path.join(repo_dir, "build", "generated", "dxil", "lod")
        os.mkdir(out_dxil_dir)

        local abi_script = path.join(repo_dir, "tools", "check_abi.py")
        if os.isfile(abi_script) then
            local py = os.getenv("PYTHON") or "python"
            os.vrunv(py, {abi_script})
        end

        local dxc = nil
        local candidates = {
            "C:\\VulkanSDK\\1.4.363.0\\Bin\\dxc.exe",
        }
        local vk_sdk = os.getenv("VULKAN_SDK")
        if vk_sdk and #vk_sdk > 0 then
            table.insert(candidates, path.join(vk_sdk, "Bin", "dxc.exe"))
        end
        for _, c in ipairs(candidates) do
            if os.isfile(c) then dxc = c; break end
        end
        if not dxc then
            import("lib.detect.find_program")
            dxc = find_program("dxc")
        end
        if not dxc then
            raise("dxc.exe not found! Install Vulkan SDK or Windows 10/11 SDK.")
        end

        local max_hlsli_mtime = 0
        for _, inc in ipairs(os.files(path.join(shader_dir, "*.hlsli"))) do
            local mt = os.mtime(inc)
            if mt > max_hlsli_mtime then max_hlsli_mtime = mt end
        end

        local shaders = {
            { "lod_terrain.hlsl",    "VSLodTerrain",      "vs_6_0", "LodTerrainVSDXIL.h",     "kLodTerrainVSDXIL" },
            { "lod_terrain.hlsl",    "PSLodTerrain",      "ps_6_0", "LodTerrainPSDXIL.h",     "kLodTerrainPSDXIL" },
            { "lod_shadow.hlsl",     "VSLodShadow",       "vs_6_0", "LodShadowVSDXIL.h",      "kLodShadowVSDXIL" },
            { "lod_composite.hlsl",  "VSLodComposite",    "vs_6_0", "LodCompositeVSDXIL.h",     "kLodCompositeVSDXIL" },
            { "lod_composite.hlsl",  "PSLodComposite",    "ps_6_0", "LodCompositePSDXIL.h",     "kLodCompositePSDXIL" },
            { "lod_composite.hlsl",  "PSLodCompositeMsaa","ps_6_0", "LodCompositeMsaaPSDXIL.h", "kLodCompositeMsaaPSDXIL" },
            { "lod_mask_build.hlsl", "CSClearNativeMask", "cs_6_0", "LodMaskClearCSDXIL.h",   "kLodMaskClearCSDXIL" },
            { "lod_mask_build.hlsl", "CSStampNativeMask", "cs_6_0", "LodMaskStampCSDXIL.h",   "kLodMaskStampCSDXIL" },
        }

        local compiled = 0
        for _, s in ipairs(shaders) do
            local src_path = path.join(shader_dir, s[1])
            local out_path = path.join(out_dxil_dir, s[4])
            local need_build = not os.isfile(out_path)
            if not need_build then
                local out_mt = os.mtime(out_path)
                if os.mtime(src_path) > out_mt or max_hlsli_mtime > out_mt then
                    need_build = true
                end
            end
            if need_build then
                os.vrunv(dxc, {
                    "-T", s[3], "-E", s[2], "-WX", "-O3",
                    "-I", shader_dir, "-Fh", out_path, "-Vn", s[5], src_path
                })
                compiled = compiled + 1
            end
        end
        if compiled > 0 then
            print("[BedrockLOD DXIL] Compiled %d/%d shaders into %s", compiled, #shaders, out_dxil_dir)
        end
    end)
rule_end()

-- Shared vendored C libraries (SQLite3 WAL + LZ4 + Miniz)
local function add_vendored_c_libs()
    add_includedirs("../third_party/sqlite3", "../third_party/lz4", "../third_party/miniz")
    add_files(
        "../third_party/sqlite3/sqlite3.c",
        "../third_party/lz4/lz4.c",
        "../third_party/miniz/miniz.c",
        {cflags = {"-w", "-DSQLITE_THREADSAFE=1", "-DSQLITE_ENABLE_WAL=1", "-DSQLITE_OMIT_LOAD_EXTENSION=1"}}
    )
end

target("BedrockLOD")
    add_rules("bedrocklod.dxil")
    set_kind("shared")
    set_languages("c++20")
    set_symbols("debug")
    if is_plat("windows") then
        add_defines("NOMINMAX", "UNICODE", "_UNICODE", "BEDROCKLOD_DLL=1")
        set_exceptions("none")
        add_cxflags("/EHa", "/utf-8", "/W4")
        add_cxflags("-Wno-microsoft-cast", "-Wno-missing-field-initializers", "-Wno-unused-function", {tools = {"clang_cl"}})
        set_toolchains(is_host("linux") and "xwin-clang-cl" or "clang-cl")
        add_syslinks("d3d12", "dxgi", "dxguid", "d3dcompiler", "user32", "kernel32", "gdi32", "advapi32", "shell32", "ole32")
    end

    add_vendored_c_libs()

    add_includedirs("../third_party/minhook/include")
    add_files(
        "../third_party/minhook/src/buffer.c",
        "../third_party/minhook/src/hook.c",
        "../third_party/minhook/src/trampoline.c",
        "../third_party/minhook/src/hde/hde64.c",
        {cflags = {"-w"}}
    )

    add_includedirs("../third_party/imgui", "../third_party/imgui/backends")
    add_files(
        "../third_party/imgui/imgui.cpp",
        "../third_party/imgui/imgui_draw.cpp",
        "../third_party/imgui/imgui_tables.cpp",
        "../third_party/imgui/imgui_widgets.cpp",
        "../third_party/imgui/backends/imgui_impl_win32.cpp",
        "../third_party/imgui/backends/imgui_impl_dx12.cpp",
        {cxflags = {"-w"}}
    )

    add_includedirs("src", "../build/generated/dxil")
    add_files(
        "src/core/*.cpp",
        "src/lod/*.cpp",
        "src/bedrock/*.cpp",
        "src/render/*.cpp",
        "src/d3d12/*.cpp",
        "src/entry/*.cpp"
    )
target_end()

target("BedrockLOD-Seeder")
    set_kind("binary")
    set_languages("c++20")
    set_symbols("debug")
    if is_plat("windows") then
        add_defines("NOMINMAX", "UNICODE", "_UNICODE", "BEDROCKLOD_SEEDER_CLI=1")
        add_cxflags("/utf-8", "/W4")
        add_cxflags("-Wno-missing-field-initializers", "-Wno-unused-function", {tools = {"clang_cl"}})
        set_toolchains(is_host("linux") and "xwin-clang-cl" or "clang-cl")
        add_syslinks("kernel32", "user32", "shell32", "ole32")
    end

    add_vendored_c_libs()

    add_includedirs("src")
    add_files(
        "src/core/Logger.cpp",
        "src/lod/BedrockLevelDbReader.cpp",
        "src/lod/ColumnBuilder.cpp",
        "src/lod/LodDatabase.cpp",
        "src/lod/LodMesher.cpp",
        "src/tools/SeederMain.cpp"
    )
target_end()
