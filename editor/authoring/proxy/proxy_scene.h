#ifndef _PROXY_SCENE_H_
#define _PROXY_SCENE_H_

#include <stdint.h>

#include <SDL3/SDL_atomic.h>

#include "proxy/proxy_bake.h"
#include "scene/scene.h"

#ifdef __cplusplus
extern "C" {
#endif

// What a scene's objects are made of, for the proxy baker : the sources (proxy/proxy_bake.h) of its models, its level
// meshes and its terrains, with the materials they're drawn with, their textures on the CPU, and the scene's baked light.
//
// It's a copy, made from the files : once the objects are added, it can be used in the background while the scene, its
// meshes and its assets are being edited, and it needs no GPU.
//
//     ProxyScene* proxies = proxy_scene_create("C:/Game/Assets/Scenes/Town.bake"); // on the editor's thread
//     proxy_scene_add(proxies, &scene.objects[i], i);
//     ...
//     proxy_scene_load(proxies, &cancelled);           // from there on, on any one
//     proxy_scene_prepare(proxies, parts, count, 512, &cancelled);
//     proxy_scene_source(proxies, part, origin, &source); // from several at once

typedef struct ProxyScene ProxyScene;

// A part of an object, drawn on its own : a model's submesh, a level mesh's triangles of the same material, or a terrain's
// chunk.
typedef struct
{
    int object;              // the number it was added with
    int part;                // within it. A level mesh's that the game doesn't show (nodraw, clip) don't count
    int triangle_count;
    double bounds[6];        // in the world : min xyz, max xyz
    uint64_t key;            // the object's, or the chunk's : hlod_object_key(), hlod_chunk_key() (hlod/hlod_data.h)
    uint64_t content;        // changes with anything that its looks come from, files included
} ProxyScenePart;

// `bake_path` : absolute, the lighting baked for the scene ; NULL, or no such file : none.
ProxyScene* proxy_scene_create(const char* bake_path);
void proxy_scene_add(ProxyScene* proxies, const SceneObject* object, int number); // nothing, for what has none of those
void proxy_scene_free(ProxyScene* proxies);

// The models, and from them the parts. 0 if cancelled.
int proxy_scene_load(ProxyScene* proxies, SDL_AtomicInt* cancelled);
int proxy_scene_part_count(const ProxyScene* proxies);
const ProxyScenePart* proxy_scene_part(const ProxyScene* proxies, int index);

// The textures of some parts, those that aren't there yet : before asking for their sources. `max_texture_size` : of the
// levels kept, 0 : all. 0 if cancelled.
int proxy_scene_prepare(ProxyScene* proxies, const int* parts, int count, int max_texture_size, SDL_AtomicInt* cancelled);

// Relative to `origin`, in the world. What it refers to belongs to `proxies`.
void proxy_scene_source(const ProxyScene* proxies, int part, const double origin[3], ProxySource* out_source);

#ifdef __cplusplus
}
#endif

#endif // _PROXY_SCENE_H_
