"""Game-side changes to the Sonic Mania decompilation for the C5. Safe to run again.

    python3 patch_mania.py <path to Sonic-Mania-Decompilation>"""
import pathlib
import sys

root = pathlib.Path(sys.argv[1])


def patch(path, edits):
    text = path.read_text()
    for old, new in edits:
        if new in text:
            continue
        assert text.count(old) == 1, (path, old)
        text = text.replace(old, new)
    path.write_text(text)


# UFO special stages: turn as far as the stick is pushed. The d-pad, the keys, or a
# stick pushed all the way turn exactly as before.
patch(root / "SonicMania/Objects/UFO/UFO_Player.c", [
    ("void UFO_Player_Input_P1(void)\n{",
     "// 256: turn fully; less: the stick is only part way over\n"
     "static int32 UFO_Player_turnScale = 256;\n\n"
     "void UFO_Player_Input_P1(void)\n{"),
    ("        if (self->left && self->right) {\n"
     "            self->left  = false;\n"
     "            self->right = false;\n"
     "        }\n",
     "        if (self->left && self->right) {\n"
     "            self->left  = false;\n"
     "            self->right = false;\n"
     "        }\n\n"
     "#if MANIA_USE_PLUS\n"
     "        float h = stick->hDelta;\n"
     "#else\n"
     "        float h = stick->hDeltaL;\n"
     "#endif\n"
     "        // from 1/4 at the stick's dead zone (0.3) to all of it at 0.85\n"
     "        UFO_Player_turnScale = 256;\n"
     "        if ((self->right && h > 0.3) || (self->left && h < -0.3)) {\n"
     "            float t = ((h < 0 ? -h : h) - 0.3f) / 0.55f;\n"
     "            if (t < 1.0f)\n"
     "                UFO_Player_turnScale = 64 + (int32)(192 * t);\n"
     "        }\n"),
    # running
    ("    if (self->right) {\n"
     "        if (self->angleZ < (turnSpeed >> 11) + 1280)\n"
     "            self->angleZ += (turnSpeed >> 14) + self->angleVel;\n"
     "    }\n"
     "    else if (self->left) {\n"
     "        if (self->angleZ > -1280 - (turnSpeed >> 11))\n"
     "            self->angleZ -= self->angleVel - (turnSpeed >> 14);\n"
     "    }\n",
     "    int32 bank = ((turnSpeed >> 11) + 1280) * UFO_Player_turnScale >> 8;\n"
     "    if (self->right) {\n"
     "        if (self->angleZ < bank)\n"
     "            self->angleZ += (turnSpeed >> 14) + self->angleVel;\n"
     "        else if (UFO_Player_turnScale < 256)\n"
     "            self->angleZ -= (self->angleZ - bank) >> 2;\n"
     "    }\n"
     "    else if (self->left) {\n"
     "        if (self->angleZ > -bank)\n"
     "            self->angleZ -= self->angleVel - (turnSpeed >> 14);\n"
     "        else if (UFO_Player_turnScale < 256)\n"
     "            self->angleZ -= (self->angleZ + bank) >> 2;\n"
     "    }\n"),
    # in the air
    ("    if (self->right) {\n"
     "        speed = (turnSpeed >> 20) + 12;\n\n"
     "        if (self->angleZ < 1280 + (turnSpeed >> 10))\n"
     "            self->angleZ += (self->angleVel >> 1) + (turnSpeed >> 14);\n"
     "    }\n"
     "    else if (self->left) {\n"
     "        speed = -12 - (turnSpeed >> 20);\n\n"
     "        if (self->angleZ > -1280 - (turnSpeed >> 10))\n"
     "            self->angleZ -= (self->angleVel >> 1) - (turnSpeed >> 14);\n"
     "    }\n",
     "    int32 bank = (1280 + (turnSpeed >> 10)) * UFO_Player_turnScale >> 8;\n"
     "    if (self->right) {\n"
     "        speed = ((turnSpeed >> 20) + 12) * UFO_Player_turnScale >> 8;\n\n"
     "        if (self->angleZ < bank)\n"
     "            self->angleZ += (self->angleVel >> 1) + (turnSpeed >> 14);\n"
     "        else if (UFO_Player_turnScale < 256)\n"
     "            self->angleZ -= (self->angleZ - bank) >> 4;\n"
     "    }\n"
     "    else if (self->left) {\n"
     "        speed = (-12 - (turnSpeed >> 20)) * UFO_Player_turnScale >> 8;\n\n"
     "        if (self->angleZ > -bank)\n"
     "            self->angleZ -= (self->angleVel >> 1) - (turnSpeed >> 14);\n"
     "        else if (UFO_Player_turnScale < 256)\n"
     "            self->angleZ -= (self->angleZ + bank) >> 4;\n"
     "    }\n"),
])
print("Sonic Mania patched for C5")
