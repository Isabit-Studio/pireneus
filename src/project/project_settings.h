#ifndef _PROJECT_SETTINGS_H_
#define _PROJECT_SETTINGS_H_

#include <stdint.h>

#include "renderer/render2d/render2d.h"
#include "renderer/render3d/render3d.h"
#include "streaming/asset_streaming.h"

#ifdef __cplusplus
extern "C" {
#endif

// A game's settings : all its runtime needs to know of its project. Plain data, stored as it is in a game's pack ; the
// project itself, its files and what only its authors use are the editor's (editor/authoring/project/project.h).

#define PROJECT_MAX_LAYERS 16

typedef enum
{
    RENDER_PATH_DEFERRED_PLUS, // see renderer/render3d
    RENDER_PATH_FORWARD_PLUS,
    RENDER_PATH_2D             // sprites only, see renderer/render2d
} RenderPath;

typedef enum
{
    QUALITY_LOW,
    QUALITY_MEDIUM,
    QUALITY_HIGH,
    QUALITY_ULTRA,
    QUALITY_CUSTOM,
    QUALITY_PRESET_COUNT
} QualityPreset;

typedef enum
{
    GRAPHICS_API_AUTO,             // the platform's own
    GRAPHICS_API_DIRECTX12,
    GRAPHICS_API_VULKAN,
    GRAPHICS_API_COUNT
} GraphicsApi;

typedef struct
{
    // Physics
    float gravity_3d[3];
    float gravity_2d[2];
    int physics_rate;        // steps per second
    int physics_substeps;
    float default_friction;
    float default_restitution;

    // Collision : named layers, and which ones collide with which (a symmetric matrix of bits).
    char layer_names[PROJECT_MAX_LAYERS][32];
    uint16_t layer_masks[PROJECT_MAX_LAYERS];

    // Character controller
    float character_speed;
    float character_sprint_multiplier;
    float character_jump_speed;
    float character_acceleration;
    float character_air_control;   // 0 to 1
    float character_max_slope;     // degrees
    float character_mass;

    // Rendering
    int render_path;               // RenderPath
    Render3DLook look;
    Render2DSettings render_2d;    // the 2D path : pixel perfect, background

    // Render quality
    int quality_preset;            // QualityPreset
    Render3DQuality quality;

    // How much of its textures and meshes a game has in video memory
    AssetStreamingSettings streaming;

    // Baked lighting (bake/bake_data.h) : whether to use it
    int use_baked_lighting;
    int occlusion_culling;

    // Audio
    float master_volume;
    float music_volume;
    float sound_volume;

    // Application
    char startup_scene[256];       // relative to the project's root
    int window_width;              // the game's window
    int window_height;
    int fullscreen;
    int graphics_api;              // GraphicsApi
} ProjectSettings;

// Fills the quality settings of a preset, for the render path. QUALITY_CUSTOM leaves them as they are.
void project_apply_quality_preset(ProjectSettings* settings, QualityPreset preset);

#ifdef __cplusplus
}
#endif

#endif // _PROJECT_SETTINGS_H_
