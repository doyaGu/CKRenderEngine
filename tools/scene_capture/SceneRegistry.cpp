#include "XBuffer.h"
#include "SceneRegistry.h"
#include <string.h>

namespace {

const XBuffer<const SceneDef *> &AllScenes()
{
    static XBuffer<const SceneDef *> scenes;
    if (scenes.IsEmpty()) {
        for (int i = 0; i < g_Scenes3DCount; ++i) scenes.PushBack(&g_Scenes3D[i]);
        for (int i = 0; i < g_Scenes2DCount; ++i) scenes.PushBack(&g_Scenes2D[i]);
        for (int i = 0; i < g_ScenesRttCount; ++i) scenes.PushBack(&g_ScenesRtt[i]);
        for (int i = 0; i < g_ScenesStencilCount; ++i) scenes.PushBack(&g_ScenesStencil[i]);
        for (int i = 0; i < g_ScenesJitCount; ++i) scenes.PushBack(&g_ScenesJit[i]);
    }
    return scenes;
}

} // namespace

int GetSceneCount()
{
    return (int)AllScenes().Size();
}

const SceneDef &GetScene(int index)
{
    return *AllScenes()[(size_t)index];
}

const SceneDef *FindScene(const char *name)
{
    if (!name)
        return NULL;
    for (const SceneDef *scene : AllScenes())
        if (strcmp(scene->Name, name) == 0)
            return scene;
    return NULL;
}
