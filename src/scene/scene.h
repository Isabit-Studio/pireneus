#ifndef _SCENE_H_
#define _SCENE_H_

#include <stdint.h>

#include "math/math3d.h"
#include "math/world_position.h"

#ifdef __cplusplus
extern "C" {
#endif

// A game scene : plain data. Objects carry a transform and optional "components" (a model, a level mesh, a sprite
// or a tilemap, a material, a light, a rigid body, a sound, scripts), all stored flat in one struct,
// so that a whole scene can be copied with `=`, for undo and for the play mode's snapshot, and stored as it is in a
// game's pack. Level meshes are the exception : they're referred to by handle (assets_level_mesh()).
//
// Positions are in 64 bits (math/world_position.h) : a scene can be of any size. One too large to be there whole is cut
// into cells, loaded around who plays : see ScenePartition.
//
// The editor saves them as JSON (editor/authoring/scene/scene_file.h).

// At once : a partitioned world may have any number of them, but a server holds what's around all of its players. Slots
// that aren't used take no memory but address space. No more than 65535 : see ObjectId.
#ifndef SCENE_MAX_OBJECTS
#define SCENE_MAX_OBJECTS 16384
#endif
#define SCENE_PATH_SIZE 192

// A model built into the engine rather than imported into the project : "builtin/sphere", flat shaded, or
// "builtin/sphere_smooth".
#define SCENE_BUILTIN_PREFIX "builtin/"
#define SCENE_BUILTIN_SMOOTH "_smooth"

// Scripts an object may have (script/pireneus_script.h).
#define SCENE_MAX_SCRIPTS 4
#define SCENE_SCRIPT_NAME_SIZE 64
#define SCENE_SCRIPT_VALUES_SIZE 512

typedef enum
{
    SCENE_BODY_NONE,
    SCENE_BODY_STATIC,
    SCENE_BODY_KINEMATIC,
    SCENE_BODY_DYNAMIC
} SceneBodyType;

typedef enum
{
    SCENE_COLLIDER_AUTO,    // chosen from the model : box, sphere, or its convex hull / triangles
    SCENE_COLLIDER_BOX,
    SCENE_COLLIDER_SPHERE,  // 3D : sphere, 2D : circle
    SCENE_COLLIDER_CAPSULE,
    SCENE_COLLIDER_CONVEX,  // 3D only : the model's convex hull
    SCENE_COLLIDER_MESH     // 3D only, static bodies : the model's triangles
} SceneColliderShape;

typedef enum
{
    SCENE_LIGHT_NONE,
    SCENE_LIGHT_POINT,
    SCENE_LIGHT_SPOT
} SceneLightType;

typedef enum
{
    SCENE_LIGHT_REALTIME,   // lit and shadowed every frame, nothing baked
    SCENE_LIGHT_MIXED,      // its direct light realtime, its bounces baked
    SCENE_LIGHT_BAKED       // all baked : free at runtime, but static
} SceneLightMode;

typedef enum
{
    SCENE_PROBE_VOLUME_NONE,
    SCENE_PROBE_VOLUME_LOCAL, // a box
    SCENE_PROBE_VOLUME_SCENE, // all of the static geometry, whatever its size
    SCENE_PROBE_VOLUME_WORLD  // everything in the scene, what moves included
} SceneProbeVolume;

typedef enum
{
    SCENE_OBJECT_ACTIVE,
    SCENE_OBJECT_INACTIVE,  // not in the game : there for scripts to activate it, or to make copies of it
    SCENE_OBJECT_DESTROYED  // while playing only : nothing anymore, a hole in the scene's objects
} SceneObjectState;

// Whether an object stays as it is while the scene is played.
typedef enum
{
    SCENE_STATIC_AUTOMATIC, // yes, if nothing can move it : no body that moves, no animation, no script
    SCENE_STATIC_ALWAYS,    // yes, though it has scripts : they never move it
    SCENE_STATIC_NEVER      // no : something else will move it, such as another object's script
} SceneStaticMode;

// What static objects are made into, or sorted by. An object can be left out of some (SceneObject::static_exclude).
typedef enum
{
    SCENE_STATIC_FOR_LIGHTING = 1, // lightmaps : it receives baked light, and casts baked shadows
    SCENE_STATIC_FOR_HLOD = 2,     // proxies : from afar, it's drawn merged with what's around it (scene/scene_hlod.h)
    SCENE_STATIC_FOR_WORLD = 4     // a partitioned scene's cells : it comes and goes with the one it's in
} SceneStaticUse;

typedef struct
{
    char name[SCENE_SCRIPT_NAME_SIZE];     // of its class ; "" : no script
    int disabled;
    char values[SCENE_SCRIPT_VALUES_SIZE]; // the properties that were given one, a "name=value" line each
} SceneScript;

typedef struct
{
    char name[64];
    double position[3];
    float rotation[3];      // Euler angles in degrees : R = Rz * Ry * Rx
    float scale[3];
    int state;              // SceneObjectState

    // Another scene, placed here : its objects are added to this one's as it's played, moved and turned with this object
    // (not scaled). It may place others itself. "" : none.
    char scene[SCENE_PATH_SIZE];

    int static_mode;        // SceneStaticMode
    int static_exclude;     // SceneStaticUse, a bit each : what it's left out of, though it's static
    int always_loaded;      // in a partitioned scene : there wherever players are, rather than with its cell
    uint32_t instance;      // while playing : which of the scenes placed in this one it comes from ; 0 : its own
    uint32_t world_id;      // while playing : the same for a server and all its clients ; 0 : made by a script
    uint32_t group;         // while playing : those whose scripts refer to each other come into the scene together ; 0 : none

    // What's drawn : a model, a level mesh (the level editor's geometry), a sprite (a textured quad in the XY
    // plane), or a tilemap (in the XY plane too, centered on the object).
    char model[SCENE_PATH_SIZE];
    uint32_t mesh;          // assets_level_mesh() ; 0 = none
    char sprite[SCENE_PATH_SIZE];
    float sprite_size[2];   // in meters
    float sprite_region[4]; // x, y, width, height in pixels ; width = 0 : the whole image
    char tilemap[SCENE_PATH_SIZE]; // a Tiled map (tiled/tiled_map.h)
    float tile_size;        // meters : a tile's height
    float tilemap_depth;    // meters between its layers, toward the camera : sprites can go in between
    char terrain[SCENE_PATH_SIZE]; // a plain, a planet or a floating island (terrain/terrain.h)

    // What stands for it from afar, whether it's a model, a level mesh or a terrain (scene/scene_impostor.h) ; "" : nothing.
    char impostor[SCENE_PATH_SIZE];
    float impostor_distance; // meters : from where it does ; 0 : as soon as its images are as sharp as the screen

    // The clip a model with a skeleton plays (scene/scene_animation.h) ; "" : none, the model as it is in its file.
    char animation[64];     // by its name in the file
    float animation_speed;  // 1 : as authored
    float animation_start;  // seconds into the clip
    int animation_loop;

    // Replaces the model's own materials, if set : by a material asset, or by the values that follow.
    int override_material;
    char material[SCENE_PATH_SIZE]; // "" : none
    float base_color[4];
    float emissive[3];
    float metallic;
    float roughness;
    float uv_scale[2];
    char albedo_texture[SCENE_PATH_SIZE];
    char normal_texture[SCENE_PATH_SIZE];
    char metallic_roughness_texture[SCENE_PATH_SIZE];

    // Light : a point or spot light (the sun is the scene's). A spot points along the object's -Y.
    int light_type;          // SceneLightType
    float light_color[3];
    float light_intensity;   // the irradiance it gives at 1 m, in the sun's units
    float light_range;       // meters
    float light_spot_angle;  // degrees : the cone's full angle
    float light_spot_softness; // 0 to 1
    int light_shadows;
    int light_mode;          // SceneLightMode

    // Reflection probe : a capture of the scene from here, baked, reflected by what's inside its box.
    int reflection_probe;
    float probe_box[3];      // the box's size, meters, centered on the object (not rotated)
    float probe_blend;       // meters : the fade inside its walls
    int probe_resolution;    // a capture face's size, texels

    // Adaptive probe volume : where the bake puts light probes, and how dense (see bake/bake.h).
    int probe_volume;        // SceneProbeVolume
    float probe_volume_size[3]; // local : the box's size, meters ; it moves, turns and scales with the object
    int probe_volume_override; // its own densities, rather than all of the project's
    int probe_volume_levels[2]; // the finest and the coarsest : 0 is the project's min spacing, each next one three times it

    // Physics
    int body_type;          // SceneBodyType
    int collider;           // SceneColliderShape
    int is_2d;              // Box2D rather than Box3D : simulated in the XY plane
    char physics_material[SCENE_PATH_SIZE]; // an asset, rather than the three values that follow ; "" : none
    float density;
    float friction;
    float restitution;
    int layer;              // collision layer, see ProjectSettings
    int is_trigger;         // it stops nothing : only scripts know of what goes through it

    // What it does : see script/pireneus_script.h. Without holes : the first one without a name ends them.
    SceneScript scripts[SCENE_MAX_SCRIPTS];

    // Sound
    char audio[SCENE_PATH_SIZE];
    float audio_volume;
    int audio_loop;
    int audio_autoplay;
    int audio_is_music;
    int audio_3d;

    // The editor's : hidden in its views (not in the game), part of its selection (not saved).
    int hidden;
    int selected;
} SceneObject;

// The sky's procedural clouds (see renderer/render3d) : a drifting layer, and its shadows on the ground.
typedef struct
{
    float coverage;         // 0 = clear, to 1 = overcast
    float density;
    float altitude;         // meters
    float scale;            // meters : the size of their features
    float wind[2];          // m/s, along X and Z
    float shadows;          // 0 to 1 : how much they shade the ground
} SceneClouds;

typedef enum
{
    SCENE_GRID_NONE,        // not partitioned : all of it is there, at all times
    SCENE_GRID_XZ,          // what a landscape needs
    SCENE_GRID_XY,          // 2D scenes
    SCENE_GRID_XYZ          // caves, towers, space
} SceneGrid;

// How a scene that's too large to be there whole is cut into cells, loaded around who plays (world/world_partition.h).
// Objects go to cells that are larger than them, from `cell_size` up to 128 times that, seen from as much further.
typedef struct
{
    int grid;               // SceneGrid
    float cell_size;        // meters : the finest cells
    float load_distance;    // meters : how close those have to be
    float view_distance;    // meters : how far the camera sees, whether the scene is partitioned or not
} ScenePartition;

// The scene's HLODs (hlod/hlod_data.h) : proxies, each a single mesh made of many static objects, drawn in their place from
// afar. How they're built, and when they're shown.
typedef struct
{
    int enabled;             // built with the game, and drawn
    float cell_size;         // meters : the finest cells. A partitioned scene has its own (ScenePartition)
    float distance;          // meters : about how far the finest proxies replace the objects ; each level after, twice as far
    float pixel_error;       // pixels : how much a proxy may differ from what it replaces, when it does, on a 1080p screen
    int max_texture_size;    // texels : of a proxy's textures
    int foliage;             // thin it out from afar (0 : all of it stays)
} HlodSettings;

typedef struct
{
    SceneObject objects[SCENE_MAX_OBJECTS];
    int count;
    int selected;           // index into objects, -1 = none

    char skybox[SCENE_PATH_SIZE]; // an HDR panorama ; "" : the procedural sky
    float sun_yaw;          // radians, around +Y
    float sun_pitch;        // radians, above the horizon
    float sun_intensity;    // relative to the sky's own sun
    int use_environment_sun; // take the sun's direction and color from the skybox, if it has one
    SceneClouds clouds;
    ScenePartition partition;
    HlodSettings hlod;

    // Where the editor's camera was when the scene was saved (an orbit around `view_target`), so it
    // reopens there. has_view = 0 : the editor's default view.
    int has_view;
    double view_target[3];
    float view_yaw;         // radians, around +Y
    float view_pitch;       // radians, above the horizon
    float view_distance;
} Scene;

void scene_init(Scene* scene);
void scene_object_init(SceneObject* object, const char* name);

// Whether it stays as it is while the scene is played (SceneStaticMode) : what can be baked, and what a game computes
// only once. Never with an animation or a body that moves, whatever it was set to.
int scene_object_is_static(const SceneObject* object);
int scene_object_is_static_for(const SceneObject* object, int use); // SceneStaticUse : and it isn't left out of it

// An object's scripts, by the name of their class.
int scene_object_script_count(const SceneObject* object);
SceneScript* scene_object_find_script(SceneObject* object, const char* name); // NULL : it has none
SceneScript* scene_object_add_script(SceneObject* object, const char* name);  // NULL : it has SCENE_MAX_SCRIPTS
void scene_object_remove_script(SceneObject* object, int index);

// From the object's space to the world's, relative to `origin` : near what it's for, as it's in floats. Row-major.
Mat4 scene_object_matrix(const SceneObject* object, WorldPos origin);

// Back from a rotation matrix (row-major 3x3 in the upper-left, unit columns) to Euler angles.
void scene_euler_from_rotation(const float rotation[9], float out_degrees[3]);
void scene_rotation_from_euler(const float degrees[3], float out_rotation[9]);

#ifdef __cplusplus
}
#endif

#endif // _SCENE_H_
