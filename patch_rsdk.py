"""Adds the C5 subsystem (RSDK_USE_C5) to an RSDKv5 checkout: copies src/ in and
hooks it into the engine's device selection. Safe to run again.

    python3 patch_rsdk.py <path to RSDKv5 (the repo, with RSDKv5/ and platforms/ inside)>"""
import pathlib
import shutil
import sys

HERE = pathlib.Path(__file__).resolve().parent
root = pathlib.Path(sys.argv[1])
rsdk = root / "RSDKv5/RSDK"
(rsdk / "Graphics/C5").mkdir(exist_ok=True)
(rsdk / "Audio/C5").mkdir(exist_ok=True)
for name, where in (("C5RenderDevice", "Graphics/C5"), ("C5AudioDevice", "Audio/C5")):
    for ext in (".hpp", ".cpp"):
        shutil.copy(HERE / "src" / (name + ext), rsdk / where / (name + ext))
for name in ("C5Video.cpp", "C5Scene3D.cpp"):
    shutil.copy(HERE / "src" / name, rsdk / "Graphics/C5" / name)


def patch(path, edits):
    text = path.read_text()
    for old, new in edits:
        if new in text:
            continue
        assert text.count(old) == 1, (path, old)
        text = text.replace(old, new)
    path.write_text(text)


patch(rsdk / "Core/RetroEngine.hpp", [
    ("#define RETRO_RENDERDEVICE_EGL  (0)\n",
     "#define RETRO_RENDERDEVICE_EGL  (0)\n#define RETRO_RENDERDEVICE_C5   (0)\n"),
    ("#define RETRO_AUDIODEVICE_OBOE (0)\n",
     "#define RETRO_AUDIODEVICE_OBOE (0)\n#define RETRO_AUDIODEVICE_C5   (0)\n"),
    # Linux: the C5 subsystem brings its own audio device instead of miniaudio
    ("#elif RETRO_PLATFORM == RETRO_LINUX\n\n#if !RETRO_AUDIODEVICE_SDL2\n",
     "#elif RETRO_PLATFORM == RETRO_LINUX\n\n#if defined(RSDK_USE_C5)\n"
     "#undef RETRO_RENDERDEVICE_C5\n#define RETRO_RENDERDEVICE_C5 (1)\n"
     "#undef RETRO_AUDIODEVICE_C5\n#define RETRO_AUDIODEVICE_C5 (1)\n"
     "#elif !RETRO_AUDIODEVICE_SDL2\n"),
    ("#else\n#error RSDK_USE_SDL2, RSDK_USE_OGL or RSDK_USE_VK must be defined.",
     "#elif defined(RSDK_USE_C5)\n#else\n#error RSDK_USE_SDL2, RSDK_USE_OGL or RSDK_USE_VK must be defined."),
])
patch(rsdk / "Graphics/Drawing.hpp", [
    ('#include "EGL/EGLRenderDevice.hpp"\n',
     '#include "EGL/EGLRenderDevice.hpp"\n#elif RETRO_RENDERDEVICE_C5\n#include "C5/C5RenderDevice.hpp"\n'),
])
patch(rsdk / "Graphics/Drawing.cpp", [
    ('#include "EGL/EGLRenderDevice.cpp"\n',
     '#include "EGL/EGLRenderDevice.cpp"\n#elif RETRO_RENDERDEVICE_C5\n#include "C5/C5RenderDevice.cpp"\n'),
])
patch(rsdk / "Audio/Audio.hpp", [
    ('#include "Oboe/OboeAudioDevice.hpp"\n',
     '#include "Oboe/OboeAudioDevice.hpp"\n#elif RETRO_AUDIODEVICE_C5\n#include "C5/C5AudioDevice.hpp"\n'),
])
# the mixer and its Vorbis decoder are float code on a slow CPU: build that file harder
patch(root / "platforms/Linux.cmake", [
    ("add_executable(RetroEngine ${RETRO_FILES})\n",
     "add_executable(RetroEngine ${RETRO_FILES})\n\n"
     "if(RETRO_SUBSYSTEM STREQUAL \"C5\")\n"
     "    set_source_files_properties(RSDKv5/RSDK/Audio/Audio.cpp PROPERTIES COMPILE_OPTIONS \"-O3;-ffast-math\")\n"
     "endif()\n"),
])
patch(rsdk / "Audio/Audio.cpp", [
    ('#include "Oboe/OboeAudioDevice.cpp"\n',
     '#include "Oboe/OboeAudioDevice.cpp"\n#elif RETRO_AUDIODEVICE_C5\n#include "C5/C5AudioDevice.cpp"\n'),
])
# video decodes on its own thread on the C5: its ProcessVideo replaces the engine's,
# which is the last thing in Video.cpp
video = rsdk / "Graphics/Video.cpp"
text = video.read_text()
if "C5/C5Video.cpp" not in text:
    assert text.count("void RSDK::ProcessVideo()\n{") == 1
    text = text.replace("void RSDK::ProcessVideo()\n{", "#if !RETRO_RENDERDEVICE_C5\nvoid RSDK::ProcessVideo()\n{")
    text = text.rstrip("\n") + "\n#else\n#include \"C5/C5Video.cpp\"\n#endif\n"
    video.write_text(text)
# Draw3DScene sorts its faces with an insertion sort, O(n^2) on scenes of up to a
# few thousand faces every frame. stable_sort keeps the same order, ties included.
patch(rsdk / "Graphics/Scene3D.cpp", [
    ('#include "RSDK/Core/RetroEngine.hpp"\n',
     '#include "RSDK/Core/RetroEngine.hpp"\n#include <algorithm>\n'),
    ("        Scene3DFace *a = scn->faceBuffer;\n\n"
     "        int i, j;\n"
     "        Scene3DFace temp;\n\n"
     "        for(i=1; i<scn->faceCount; i++)\n"
     "        {\n"
     "            temp = a[i];\n"
     "            j = i-1;\n"
     "            while(j>=0 && a[j].depth < temp.depth)\n"
     "            {\n"
     "                a[j+1] = a[j];\n"
     "                j -= 1;\n"
     "            }\n"
     "            a[j+1] = temp;\n"
     "        }\n",
     "        std::stable_sort(scn->faceBuffer, scn->faceBuffer + scn->faceCount,\n"
     "                         [](const Scene3DFace &x, const Scene3DFace &y) { return x.depth > y.depth; });\n"),
])
# Prepare3DScene zeroed every buffer up to the scene's vertex limit (330 KB for a
# 4096-vertex scene) on each call, several times a frame in the UFO stages. The
# buffers start zeroed and are only written up to vertexCount/faceCount, so
# clearing what the last frame used leaves them exactly as before.
patch(rsdk / "Graphics/Scene3D.hpp", [
    ("        scn->vertexCount = 0;\n"
     "        scn->faceCount   = 0;\n\n"
     "        memset(scn->vertices, 0, sizeof(Scene3DVertex) * scn->vertLimit);\n"
     "        memset(scn->normals, 0, sizeof(Scene3DVertex) * scn->vertLimit);\n"
     "        memset(scn->faceVertCounts, 0, sizeof(uint8) * scn->vertLimit);\n"
     "        memset(scn->faceBuffer, 0, sizeof(Scene3DFace) * scn->vertLimit);\n",
     "        uint32 verts = scn->vertexCount < scn->vertLimit ? scn->vertexCount : scn->vertLimit;\n"
     "        uint32 faces = scn->faceCount < scn->vertLimit ? scn->faceCount : scn->vertLimit;\n"
     "        scn->vertexCount = 0;\n"
     "        scn->faceCount   = 0;\n\n"
     "        memset(scn->vertices, 0, sizeof(Scene3DVertex) * verts);\n"
     "        memset(scn->normals, 0, sizeof(Scene3DVertex) * verts);\n"
     "        memset(scn->faceVertCounts, 0, sizeof(uint8) * faces);\n"
     "        memset(scn->faceBuffer, 0, sizeof(Scene3DFace) * faces);\n"),
])
# The UFO special stages' 3D: each model vertex transformed, projected and lit
# once instead of once per face corner (src/C5Scene3D.cpp). Same pixels;
# C5_FAST=0 goes back to the engine's own loops.
patch(rsdk / "Graphics/Scene3D.cpp", [
    ("    MODEL_USECOLOURS  = 1 << 2,\n};\n",
     "    MODEL_USECOLOURS  = 1 << 2,\n};\n\n#include \"C5/C5Scene3D.cpp\"\n"),
    ("void RSDK::AddModelToScene(uint16 modelFrames, uint16 sceneIndex, uint8 drawMode, Matrix *matWorld, Matrix *matNormals, color color)\n{\n",
     "void RSDK::AddModelToScene(uint16 modelFrames, uint16 sceneIndex, uint8 drawMode, Matrix *matWorld, Matrix *matNormals, color color)\n{\n"
     "    if (C5::fastEngine) {\n"
     "        C5::AddModel(modelFrames, sceneIndex, NULL, drawMode, matWorld, matNormals, color, false);\n"
     "        return;\n"
     "    }\n"),
    ("void RSDK::AddMeshFrameToScene(uint16 modelFrames, uint16 sceneIndex, Animator *animator, uint8 drawMode, Matrix *matWorld, Matrix *matNormals,\n"
     "                               color color)\n{\n",
     "void RSDK::AddMeshFrameToScene(uint16 modelFrames, uint16 sceneIndex, Animator *animator, uint8 drawMode, Matrix *matWorld, Matrix *matNormals,\n"
     "                               color color)\n{\n"
     "    if (C5::fastEngine) {\n"
     "        C5::AddModel(modelFrames, sceneIndex, animator, drawMode, matWorld, matNormals, color, true);\n"
     "        return;\n"
     "    }\n"),
    ("void RSDK::Draw3DScene(uint16 sceneID)\n{\n",
     "void RSDK::Draw3DScene(uint16 sceneID)\n{\n"
     "    if (C5::fastEngine && C5::Draw3DScene(sceneID))\n"
     "        return;\n"),
])
# DrawLayerRotozoom (the UFO stages' floor) looked the tile up again for every
# pixel; it only changes when the position moves into another 16x16 tile.
ROTOZOOM_LOOP = ("        for (int32 cx = 0; cx < lineSize; ++cx) {\n"
                 "            int32 tx = posX >> 20;\n"
                 "            int32 ty = posY >> 20;\n"
                 "            int32 x  = FROM_FIXED(posX) & 0xF;\n"
                 "            int32 y  = FROM_FIXED(posY) & 0xF;\n\n"
                 "            uint16 tile = layout[((width >> 4) & tx) + (((height >> 4) & ty) << layer->widthShift)] & 0xFFF;\n"
                 "            uint8 idx   = tilesetPixels[TILE_SIZE * (y + TILE_SIZE * tile) + x];\n")
ROTOZOOM_FAST = ("        if (C5::fastEngine) {\n"
                 "            int32 dx = scanline->deform.x, dy = scanline->deform.y;\n"
                 "            int32 wmask = width >> 4, hmask = height >> 4, wshift = layer->widthShift;\n"
                 "            int32 lastKey           = -1;\n"
                 "            const uint8 *tilePixels = tilesetPixels;\n"
                 "            for (int32 cx = 0; cx < lineSize; ++cx) {\n"
                 "                int32 key = (wmask & (posX >> 20)) + ((hmask & (posY >> 20)) << wshift);\n"
                 "                if (key != lastKey) {\n"
                 "                    lastKey    = key;\n"
                 "                    tilePixels = &tilesetPixels[TILE_SIZE * TILE_SIZE * (layout[key] & 0xFFF)];\n"
                 "                }\n"
                 "                uint8 idx = tilePixels[TILE_SIZE * (FROM_FIXED(posY) & 0xF) + (FROM_FIXED(posX) & 0xF)];\n"
                 "                if (idx)\n"
                 "                    *frameBuffer = activePalette[idx];\n"
                 "                posX += dx;\n"
                 "                posY += dy;\n"
                 "                ++frameBuffer;\n"
                 "            }\n"
                 "        }\n"
                 "        else\n")
patch(rsdk / "Scene/Scene.cpp", [
    ('#include "RSDK/Core/RetroEngine.hpp"\n',
     '#include "RSDK/Core/RetroEngine.hpp"\n\nnamespace C5\n{\nextern bool fastEngine;\n}\n'),
    (ROTOZOOM_LOOP, ROTOZOOM_FAST + ROTOZOOM_LOOP),
])
# foreach_all walks every entity slot (2368 of them, about 1.1 KB apart), so each
# step is a cache miss; objects such as Oil Ocean's warp doors do it every frame.
# Asking for the slot 16 ahead hides the memory latency. The loop is unchanged.
patch(rsdk / "Scene/Object.cpp", [
    ("    for (; foreachStackPtr->id < ENTITY_COUNT; ++foreachStackPtr->id) {\n"
     "        Entity *nextEntity = &objectEntityList[foreachStackPtr->id];\n"
     "        if (nextEntity->classID == classID) {\n",
     "    for (; foreachStackPtr->id < ENTITY_COUNT; ++foreachStackPtr->id) {\n"
     "        Entity *nextEntity = &objectEntityList[foreachStackPtr->id];\n"
     "        __builtin_prefetch(&objectEntityList[foreachStackPtr->id + 16].classID);\n"
     "        if (nextEntity->classID == classID) {\n"),
])
# DrawDeformedSprite works out the source row for every pixel. Oil Ocean's full-screen
# smog only deforms sideways (deform.y = 0), so on such a line the row is found once.
# The pixels drawn are the same; other lines keep the original loop.
DEFORM_LOOP = ("                for (int32 i = 0; i < currentScreen->pitch; ++i) {\n"
               "                    uint8 palIndex = pixels[((FROM_FIXED(ly) & height) << lineSize) + (FROM_FIXED(lx) & width)];\n"
               "{set}\n"
               "                    lx += dx;\n"
               "                    ly += dy;\n"
               "                    ++frameBuffer;\n"
               "                }\n")
DEFORM_ROW = ("                if (!dy) {\n"
              "                    uint8 *row = &pixels[(FROM_FIXED(ly) & height) << lineSize];\n"
              "                    int32 count = currentScreen->pitch;\n"
              "                    for (int32 i = 0; i < count; ++i) {\n"
              "                        uint8 palIndex = row[FROM_FIXED(lx) & width];\n"
              "{set}\n"
              "                        lx += dx;\n"
              "                        ++frameBuffer;\n"
              "                    }\n"
              "                }\n"
              "                else\n")
SET_BLEND = ("                    if (palIndex)\n"
             "                        setPixelBlend(activePalette[palIndex], *frameBuffer);\n")
SET_ALPHA = ("                    if (palIndex) {\n"
             "                        setPixelAlpha(activePalette[palIndex], *frameBuffer, alpha);\n"
             "                    }\n")
edits = []
for setter in (SET_BLEND, SET_ALPHA):
    old = DEFORM_LOOP.replace("{set}\n", setter + "\n")
    inner = "".join("    " + l if l.strip() else l for l in setter.splitlines(True))
    edits.append((old, DEFORM_ROW.replace("{set}\n", inner) + old))
patch(rsdk / "Graphics/Drawing.cpp", edits)
# No log.txt unless C5_LOG=1. The engine logs every file it loads, every missing
# static object file and the game's save progress: 50,000 lines for an evening's
# play, each written by opening and closing the file. Without it, ordinary lines
# aren't even put together; errors still stop the game as they did.
patch(rsdk / "Dev/Debug.cpp", [
    ("void RSDK::PrintLog(int32 mode, const char *message, ...)\n{\n#if !RETRO_DISABLE_LOG\n    if (engineDebugMode) {\n",
     "#if RETRO_RENDERDEVICE_C5\n"
     "static bool32 C5Logging()\n"
     "{\n"
     "    static int32 on = -1;\n"
     "    if (on < 0) {\n"
     "        const char *env = getenv(\"C5_LOG\");\n"
     "        on              = env && *env && strcmp(env, \"0\");\n"
     "    }\n"
     "    return on;\n"
     "}\n"
     "#endif\n\n"
     "void RSDK::PrintLog(int32 mode, const char *message, ...)\n{\n#if !RETRO_DISABLE_LOG\n"
     "#if RETRO_RENDERDEVICE_C5\n"
     "    if (mode == PRINT_NORMAL && !engine.consoleEnabled && !C5Logging())\n"
     "        return;\n"
     "#endif\n"
     "    if (engineDebugMode) {\n"),
    ("        char logPath[0x100];\n"
     "        sprintf_s(logPath, sizeof(logPath), \"%slog.txt\", SKU::userFileDir);\n"
     "        FileIO *file = fOpen(logPath, \"a\");\n",
     "#if RETRO_RENDERDEVICE_C5\n"
     "        if (!C5Logging())\n"
     "            return;\n"
     "#endif\n"
     "        char logPath[0x100];\n"
     "        sprintf_s(logPath, sizeof(logPath), \"%slog.txt\", SKU::userFileDir);\n"
     "        FileIO *file = fOpen(logPath, \"a\");\n"),
])
print("RSDKv5 patched for C5")
