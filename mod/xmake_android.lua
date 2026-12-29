-- BedrockLOD Standalone Android ARM64 NDK + Linux (mcpelauncher) Build Definition
-- Produces: libbedrocklod.so (OS-free C++20 core + GLES 3.2 RHI backend + vendored SQLite3/LZ4/miniz)
-- Usage:
--   Android ARM64: xmake f -f xmake_android.lua -p android -a arm64-v8a --ndk=$ANDROID_NDK_HOME -m release && xmake -f xmake_android.lua
--   Linux native:  xmake f -f xmake_android.lua -p linux -a x86_64 -m release && xmake -f xmake_android.lua

set_project("BedrockLOD-GLES32")
set_version("2.0.0")
add_rules("mode.debug", "mode.release")

option("validate_shaders")
    set_default(true)
    set_showmenu(true)
    set_description("Run glslangValidator on shaders/gles32/*.vert and *.frag before build if available")
option_end()

rule("bedrocklod.gles32_validate")
    before_build(function (target)
        if not has_config("validate_shaders") then return end
        import("lib.detect.find_program")
        local glslang = find_program("glslangValidator")
        if not glslang then
            local vk_sdk = os.getenv("VULKAN_SDK")
            if vk_sdk and #vk_sdk > 0 then
                local candidate = path.join(vk_sdk, "Bin", is_host("windows") and "glslangValidator.exe" or "glslangValidator")
                if os.isfile(candidate) then glslang = candidate end
            end
        end
        if not glslang then
            print("[BedrockLOD GLES32] glslangValidator not found in PATH; skipping offline GLSL ES 3.20 validation.")
            return
        end

        local shader_dir = path.join(os.projectdir(), "shaders", "gles32")
        local stages = {
            "lod_terrain.vert",
            "lod_terrain.frag",
            "lod_shadow.vert",
            "lod_shadow.frag",
            "lod_composite.vert",
            "lod_composite.frag",
        }
        for _, name in ipairs(stages) do
            os.vrunv(glslang, { path.join(shader_dir, name) })
        end
        print("[BedrockLOD GLES32] Validated %d GLSL ES 3.20 shaders via glslangValidator.", #stages)
    end)
rule_end()

local function add_vendored_c_libs()
    add_includedirs("../third_party/sqlite3", "../third_party/lz4", "../third_party/miniz")
    add_files(
        "../third_party/sqlite3/sqlite3.c",
        "../third_party/lz4/lz4.c",
        "../third_party/miniz/miniz.c",
        {
            cflags = {
                "-w",
                "-fPIC",
                "-DSQLITE_THREADSAFE=1",
                "-DSQLITE_ENABLE_WAL=1",
                "-DSQLITE_OMIT_LOAD_EXTENSION=1",
                "-DSQLITE_TEMP_STORE=2"
            }
        }
    )
end

target("bedrocklod")
    add_rules("bedrocklod.gles32_validate")
    set_kind("shared")
    set_basename("bedrocklod") -- emits libbedrocklod.so on Android & Linux
    set_languages("c++20")
    set_symbols("debug")

    add_defines(
        "BEDROCKLOD_GLES32=1",
        "BEDROCKLOD_PORTABLE_CORE=1"
    )

    if is_plat("android") then
        add_defines("BEDROCKLOD_ANDROID=1", "BEDROCKLOD_MOBILE_BUDGET=1")
        add_syslinks("log", "android", "dl", "m")
        add_cxflags("-fPIC", "-fvisibility=hidden", "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Wno-unused-function", {force = true})
        add_shflags("-Wl,--gc-sections", "-Wl,-z,max-page-size=16384", {force = true})
    elseif is_plat("linux") then
        add_defines("BEDROCKLOD_LINUX_MCPELAUNCHER=1")
        add_syslinks("dl", "pthread", "m")
        add_cxflags("-fPIC", "-fvisibility=hidden", "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Wno-unused-function", {force = true})
        add_shflags("-Wl,--gc-sections", {force = true})
    end

    if is_mode("release") then
        set_optimize("fastest")
    end

    add_vendored_c_libs()

    -- Note: GLES 3.2 and EGL entrypoints are dynamically loaded via dlopen/eglGetProcAddress
    -- inside Gles32Backend.cpp so this target never hard-links desktop OpenGL (libGL.so).
    add_includedirs("src")
    add_files(
        "src/core/Logger.cpp",
        "src/lod/BedrockLevelDbReader.cpp",
        "src/lod/ColumnBuilder.cpp",
        "src/lod/LodDatabase.cpp",
        "src/lod/LodMesher.cpp",
        "src/rhi/Gles32Backend.cpp"
    )
target_end()
