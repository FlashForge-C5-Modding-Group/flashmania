// 3D scenes without repeated work, for the UFO special stages. Included into
// Scene3D.cpp by patch_rsdk.py; the engine's functions call these first.
//
// AddModelToScene and AddMeshFrameToScene transform every face corner, so a
// vertex shared by four faces is transformed four times. Here each model vertex
// is transformed (and, for a mesh, interpolated) once and copied to its corners.
//
// Draw3DScene in S3D_SOLIDCOLOR_SHADED_BLENDED_SCREEN mode (the UFO stages)
// projects and lights every corner: two divisions and the lighting each. Each
// corner now carries the id of the vertex it was copied from (cornerIds), and a
// vertex is projected and lit once per draw, from its first corner, with the
// engine's own arithmetic. The scene comes out the same, pixel for pixel.
//
// C5_FAST=0 turns these off, and the shortcut in DrawLayerRotozoom, to compare.

namespace C5
{

bool fastEngine = !getenv("C5_FAST") || atoi(getenv("C5_FAST")) != 0;

// The model vertex each scene corner was copied from: the scene index of the
// model's first corner plus the vertex's number in the model, or the corner's
// own index where corners aren't shared. Below the scene's vertex limit either way.
uint16 cornerIds[SCENE3D_COUNT][SCENE3D_VERT_COUNT];

// one model's vertices, transformed
struct Transformed {
    int32 x, y, z, nx, ny, nz;
};
Transformed shared[SCENE3D_VERT_COUNT];

struct Lit {
    uint32 stamp; // the draw it was worked out in
    bool32 valid; // in front of the camera
    int32 x, y;
    uint32 color;
};
Lit lit[SCENE3D_VERT_COUNT];
uint32 litStamp;

inline void TransformPosition(Transformed *out, int32 x, int32 y, int32 z, const Matrix *m)
{
    out->x = m->values[0][3] + (z * m->values[0][2] >> 8) + (m->values[0][0] * x >> 8) + (m->values[0][1] * y >> 8);
    out->y = m->values[1][3] + (y * m->values[1][1] >> 8) + (z * m->values[1][2] >> 8) + (m->values[1][0] * x >> 8);
    out->z = m->values[2][3] + (x * m->values[2][0] >> 8) + (m->values[2][2] * z >> 8) + (m->values[2][1] * y >> 8);
}

inline void TransformNormal(Transformed *out, int32 nx, int32 ny, int32 nz, const Matrix *m)
{
    out->nx = (nz * m->values[0][2] >> 8) + (nx * m->values[0][0] >> 8) + (m->values[0][1] * ny >> 8);
    out->ny = (ny * m->values[1][1] >> 8) + (nz * m->values[1][2] >> 8) + (nx * m->values[1][0] >> 8);
    out->nz = (ny * m->values[2][1] >> 8) + (m->values[2][0] * nx >> 8) + (nz * m->values[2][2] >> 8);
}

// Model vertex k, for this frame: a mesh's is between two animation frames
inline void TransformVertex(Transformed *out, const Model *mdl, int32 k, int32 frameOffset, int32 nextOffset, int32 interpolate, bool mesh,
                            const Matrix *matWorld, const Matrix *matNormals)
{
    const ModelVertex *v = &mdl->vertices[frameOffset + k];
    int32 x = v->x, y = v->y, z = v->z;
    int32 nx = v->nx, ny = v->ny, nz = v->nz;
    if (mesh) {
        const ModelVertex *n = &mdl->vertices[nextOffset + k];
        x += (interpolate * (n->x - v->x)) >> 8;
        y += (interpolate * (n->y - v->y)) >> 8;
        z += (interpolate * (n->z - v->z)) >> 8;
        if (matNormals) {
            nx += (interpolate * (n->nx - v->nx)) >> 8;
            ny += (interpolate * (n->ny - v->ny)) >> 8;
            nz += (interpolate * (n->nz - v->nz)) >> 8;
        }
    }
    TransformPosition(out, x, y, z, matWorld);
    if (matNormals)
        TransformNormal(out, nx, ny, nz, matNormals);
}

// AddModelToScene (animator NULL) and AddMeshFrameToScene, with the engine's checks
void AddModel(uint16 modelFrames, uint16 sceneIndex, Animator *animator, uint8 drawMode, Matrix *matWorld, Matrix *matNormals, color color,
              bool mesh)
{
    if (modelFrames >= MODEL_COUNT || sceneIndex >= SCENE3D_COUNT || !matWorld || (mesh && !animator))
        return;
    Model *mdl   = &modelList[modelFrames];
    Scene3D *scn = &scene3DList[sceneIndex];
    int32 base   = scn->vertexCount;
    int32 indCnt = mdl->indexCount;
    if (scn->vertLimit - base < indCnt)
        return;

    uint8 *faceVertCounts = &scn->faceVertCounts[scn->faceCount];
    scn->vertexCount += indCnt;
    scn->drawMode = drawMode;
    scn->faceCount += indCnt / mdl->faceVertCount;

    int32 frameOffset = 0, nextOffset = 0, interpolate = 0;
    if (mesh) {
        int32 nextFrame = animator->frameID + 1;
        if (nextFrame >= animator->frameCount)
            nextFrame = animator->loopIndex;
        frameOffset = animator->frameID * mdl->vertCount;
        nextOffset  = nextFrame * mdl->vertCount;
        interpolate = animator->timer;
    }

    // which of the engine's cases: normals only with USENORMALS and a normal
    // matrix, the model's colors only with both USENORMALS and USECOLOURS
    bool normals   = false;
    bool ownColors = false;
    if (mdl->flags == MODEL_USENORMALS || mdl->flags == (MODEL_USENORMALS | MODEL_USECOLOURS)) {
        normals   = matNormals != NULL;
        ownColors = mdl->flags == (MODEL_USENORMALS | MODEL_USECOLOURS);
    }
    Matrix *normalMatrix = normals ? matNormals : NULL;

    // shared when there are fewer vertices than corners, as in any closed model
    bool share = mdl->vertCount <= indCnt;
    if (share) {
        for (int32 k = 0; k < mdl->vertCount; ++k)
            TransformVertex(&shared[k], mdl, k, frameOffset, nextOffset, interpolate, mesh, matWorld, normalMatrix);
    }

    uint16 *ids   = cornerIds[sceneIndex];
    uint16 *index = mdl->indices;
    int32 vertID  = base;
    int32 i = 0, f = 0;
    while (i < indCnt) {
        faceVertCounts[f++] = mdl->faceVertCount;
        for (int32 c = 0; c < mdl->faceVertCount; ++c) {
            int32 k = index[i];
            Transformed one;
            const Transformed *t = &shared[k];
            if (!share) {
                TransformVertex(&one, mdl, k, frameOffset, nextOffset, interpolate, mesh, matWorld, normalMatrix);
                t = &one;
            }
            Scene3DVertex *vertex = &scn->vertices[vertID];
            vertex->x             = t->x;
            vertex->y             = t->y;
            vertex->z             = t->z;
            if (normals) {
                vertex->nx = t->nx;
                vertex->ny = t->ny;
                vertex->nz = t->nz;
            }
            vertex->color = ownColors ? mdl->colors[k].color : color;
            ids[vertID]   = share ? base + k : vertID;
            ++vertID;
            ++i;
        }
    }
}

// Draw3DScene for S3D_SOLIDCOLOR_SHADED_BLENDED_SCREEN; false for the other modes
bool Draw3DScene(uint16 sceneID)
{
    if (sceneID >= SCENE3D_COUNT)
        return false;
    Scene3D *scn = &scene3DList[sceneID];
    if (scn->drawMode != S3D_SOLIDCOLOR_SHADED_BLENDED_SCREEN)
        return false;
    Entity *entity = sceneInfo.entity;

    // each face's depth, as the engine works it out, then the same sort
    Scene3DVertex *vertices = scn->vertices;
    Scene3DFace *faceBuffer = scn->faceBuffer;
    uint8 *faceVertCounts   = scn->faceVertCounts;
    int32 vertIndex         = 0;
    for (int32 i = 0; i < scn->faceCount; ++i) {
        switch (*faceVertCounts) {
            default:
            case 1:
                faceBuffer->depth = vertices[0].z;
                vertices += *faceVertCounts;
                break;
            case 2:
                faceBuffer->depth = vertices[0].z >> 1;
                faceBuffer->depth += vertices[1].z >> 1;
                vertices += 2;
                break;
            case 3:
                faceBuffer->depth = vertices[0].z >> 1;
                faceBuffer->depth = (faceBuffer->depth + (vertices[1].z >> 1)) >> 1;
                faceBuffer->depth += vertices[2].z >> 1;
                vertices += 3;
                break;
            case 4:
                faceBuffer->depth = vertices[0].z >> 2;
                faceBuffer->depth += vertices[1].z >> 2;
                faceBuffer->depth += vertices[2].z >> 2;
                faceBuffer->depth += vertices[3].z >> 2;
                vertices += 4;
                break;
        }
        faceBuffer->index = vertIndex;
        vertIndex += *faceVertCounts;
        ++faceBuffer;
        ++faceVertCounts;
    }
    std::stable_sort(scn->faceBuffer, scn->faceBuffer + scn->faceCount,
                     [](const Scene3DFace &x, const Scene3DFace &y) { return x.depth > y.depth; });

    if (++litStamp == 0) { // after 4 billion draws: every entry would look current
        memset(lit, 0, sizeof(lit));
        litStamp = 1;
    }
    const uint16 *ids = cornerIds[sceneID];
    // the engine takes each face's vertex count in face order, not sorted order
    uint8 *vertCnt = scn->faceVertCounts;
    Vector2 vertPos[4];
    uint32 vertClrs[4];
    for (int32 f = 0; f < scn->faceCount; ++f) {
        int32 first             = scn->faceBuffer[f].index;
        Scene3DVertex *drawVert = &scn->vertices[first];
        int32 vertCount         = *vertCnt;

        int32 v = 0;
        for (; v < vertCount && v < 0xFF; ++v) {
            Lit *l = &lit[ids[first + v]];
            if (l->stamp != litStamp) {
                l->stamp    = litStamp;
                int32 vertZ = drawVert[v].z;
                l->valid    = vertZ >= 0x100;
                if (l->valid) {
                    l->x = (currentScreen->center.x << 16) + ((drawVert[v].x << scn->projectionX) / vertZ << 16);
                    l->y = (currentScreen->center.y << 16) - ((drawVert[v].y << scn->projectionY) / vertZ << 16);

                    int32 normal    = drawVert[v].ny;
                    int32 normalVal = (normal >> 2) * (abs(normal) >> 2);

                    int32 specular = normalVal >> 6 >> scn->specularIntensityX;
                    specular       = CLAMP(specular, 0x00, 0xFF);
                    int32 r = specular + ((int32)((drawVert[v].color >> 16) & 0xFF) * ((normal >> 10) + scn->diffuseX) >> scn->diffuseIntensityX);

                    specular = normalVal >> 6 >> scn->specularIntensityY;
                    specular = CLAMP(specular, 0x00, 0xFF);
                    int32 g  = specular + ((int32)((drawVert[v].color >> 8) & 0xFF) * ((normal >> 10) + scn->diffuseY) >> scn->diffuseIntensityY);

                    specular = normalVal >> 6 >> scn->specularIntensityZ;
                    specular = CLAMP(specular, 0x00, 0xFF);
                    int32 b  = specular + ((int32)((drawVert[v].color >> 0) & 0xFF) * ((normal >> 10) + scn->diffuseZ) >> scn->diffuseIntensityZ);

                    r = CLAMP(r, 0x00, 0xFF);
                    g = CLAMP(g, 0x00, 0xFF);
                    b = CLAMP(b, 0x00, 0xFF);

                    l->color = (r << 16) | (g << 8) | (b << 0);
                }
            }
            if (!l->valid) {
                v = 0xFF;
                break;
            }
            vertPos[v].x = l->x;
            vertPos[v].y = l->y;
            vertClrs[v]  = l->color;
        }

        if (v < 0xFF)
            DrawBlendedFace(vertPos, vertClrs, *vertCnt, entity->alpha, entity->inkEffect);
        vertCnt++;
    }
    return true;
}

} // namespace C5
