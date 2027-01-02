#ifndef _PIRENEUS_SCRIPT_H_
#define _PIRENEUS_SCRIPT_H_

// The scripting API : what a game's own code includes, and all it needs. See docs/Scripting.md.
//
// Scripts are C (or C++) files in a project's Scripts folder. Each class of scripts is a struct of callbacks, that the
// editor lists in Add Component ; each object it's put on gets its own data. They're compiled with the project, into a
// library next to the game or into the game itself : the same sources do for both.
//
//     #include "pireneus_script.h"
//
//     typedef struct
//     {
//         float speed;
//     } Spinner;
//
//     static const ScriptProperty properties[] = {
//         SCRIPT_FLOAT(Spinner, speed, 90.0f, 0.0f, 720.0f, "Degrees per second"),
//         SCRIPT_END
//     };
//
//     static void update(ObjectId self, void* data, float delta_time)
//     {
//         Spinner* spinner = (Spinner*)data;
//         Vec3 rotation = engine->object.rotation(self);
//         rotation.y += spinner->speed * delta_time;
//         engine->object.set_rotation(self, rotation);
//     }
//
//     PIRENEUS_SCRIPT(Spinner) = {
//         .name = "Spinner",
//         .data_size = sizeof(Spinner),
//         .properties = properties,
//         .update = update
//     };
//
// Everything goes through `engine`, a table of functions : scripts link with nothing. They run on the main thread, in
// the order of the scene's objects.
//
// Units are meters, seconds, kilograms, and degrees. 3D is right-handed, +Y up ; 2D is its XY plane.
//
// Positions are in 64 bits (WorldPos), everything else in 32 (Vec3) : a direction, a speed, or what's between two
// positions, which world_sub() gives. The world can then be of any size (math/world_position.h).

#include <stddef.h>
#include <stdint.h>

#include "math/math3d.h"
#include "math/world_position.h"
#include "physics/physics_body.h"
#include "platforms/platforms_scancodes.h"
#include "scene/scene.h"
#include "scene/scene_view.h"
#include "terrain/terrain.h"

#ifdef __cplusplus
extern "C" {
#endif

// Changes with anything below : a library made for another version is refused, rather than crashing.
#define PIRENEUS_SCRIPT_VERSION 2

// --- Handles --------------------------------------------------------------------------------------------

// An object of the scene being played. 0 : none. It stays safe to use once the object is destroyed : functions given
// one that no longer exists do nothing, and return 0.
typedef uint32_t ObjectId;

typedef uint32_t SoundId; // a sound being played ; 0 : none

// --- Properties : what the editor's inspector shows of a script ----------------------------------------

typedef enum
{
    SCRIPT_PROPERTY_END,    // the last one of the list
    SCRIPT_PROPERTY_FLOAT,  // float
    SCRIPT_PROPERTY_INT,    // int
    SCRIPT_PROPERTY_BOOL,   // int
    SCRIPT_PROPERTY_ENUM,   // int : the index of one of the choices
    SCRIPT_PROPERTY_VEC2,   // float[2]
    SCRIPT_PROPERTY_VEC3,   // Vec3
    SCRIPT_PROPERTY_COLOR,  // float[4], linear
    SCRIPT_PROPERTY_STRING, // char[]
    SCRIPT_PROPERTY_ASSET,  // char[SCENE_PATH_SIZE] : a path, ready for the functions taking one
    SCRIPT_PROPERTY_CLIP,   // char[] : one of the animations of the object's model
    SCRIPT_PROPERTY_OBJECT  // ObjectId : the object with that name
} ScriptPropertyType;

typedef enum
{
    SCRIPT_ASSET_MODEL,
    SCRIPT_ASSET_SPRITE,
    SCRIPT_ASSET_TEXTURE,
    SCRIPT_ASSET_AUDIO,
    SCRIPT_ASSET_MATERIAL,
    SCRIPT_ASSET_SCENE,
    SCRIPT_ASSET_TILEMAP,
    SCRIPT_ASSET_SKYBOX,
    SCRIPT_ASSET_TERRAIN
} ScriptAssetType;

typedef struct
{
    int type;               // ScriptPropertyType
    const char* name;       // the field's : what scenes store
    size_t offset;          // in the script's data
    size_t size;
    float value[4];         // its default
    const char* text;       // its default, for texts ; the choices of an enum : "Walk|Run|Fly"
    float minimum;          // no limits if both are the same
    float maximum;
    int asset;              // ScriptAssetType
    const char* help;       // the inspector's tooltip
    const char* setting;    // the project setting its default comes from, rather than `value` ; NULL : none
} ScriptProperty;

// (type of the script's data, field, default..., limits, help). Limits of 0, 0 : none.
#define SCRIPT_FLOAT(type, field, value, minimum, maximum, help) \
    { SCRIPT_PROPERTY_FLOAT, #field, offsetof(type, field), sizeof(((type*)0)->field), { (value) }, NULL, (minimum), (maximum), 0, (help), NULL }
#define SCRIPT_INT(type, field, value, minimum, maximum, help) \
    { SCRIPT_PROPERTY_INT, #field, offsetof(type, field), sizeof(((type*)0)->field), { (float)(value) }, NULL, (float)(minimum), (float)(maximum), 0, (help), NULL }
#define SCRIPT_BOOL(type, field, value, help) \
    { SCRIPT_PROPERTY_BOOL, #field, offsetof(type, field), sizeof(((type*)0)->field), { (float)(value) }, NULL, 0.0f, 0.0f, 0, (help), NULL }
#define SCRIPT_ENUM(type, field, value, choices, help) \
    { SCRIPT_PROPERTY_ENUM, #field, offsetof(type, field), sizeof(((type*)0)->field), { (float)(value) }, (choices), 0.0f, 0.0f, 0, (help), NULL }
#define SCRIPT_VEC2(type, field, x, y, help) \
    { SCRIPT_PROPERTY_VEC2, #field, offsetof(type, field), sizeof(((type*)0)->field), { (x), (y) }, NULL, 0.0f, 0.0f, 0, (help), NULL }
#define SCRIPT_VEC3(type, field, x, y, z, help) \
    { SCRIPT_PROPERTY_VEC3, #field, offsetof(type, field), sizeof(((type*)0)->field), { (x), (y), (z) }, NULL, 0.0f, 0.0f, 0, (help), NULL }
#define SCRIPT_COLOR(type, field, r, g, b, a, help) \
    { SCRIPT_PROPERTY_COLOR, #field, offsetof(type, field), sizeof(((type*)0)->field), { (r), (g), (b), (a) }, NULL, 0.0f, 0.0f, 0, (help), NULL }
#define SCRIPT_STRING(type, field, value, help) \
    { SCRIPT_PROPERTY_STRING, #field, offsetof(type, field), sizeof(((type*)0)->field), { 0.0f }, (value), 0.0f, 0.0f, 0, (help), NULL }
#define SCRIPT_ASSET(type, field, asset, help) \
    { SCRIPT_PROPERTY_ASSET, #field, offsetof(type, field), sizeof(((type*)0)->field), { 0.0f }, NULL, 0.0f, 0.0f, (asset), (help), NULL }
#define SCRIPT_CLIP(type, field, help) \
    { SCRIPT_PROPERTY_CLIP, #field, offsetof(type, field), sizeof(((type*)0)->field), { 0.0f }, NULL, 0.0f, 0.0f, 0, (help), NULL }
#define SCRIPT_OBJECT(type, field, help) \
    { SCRIPT_PROPERTY_OBJECT, #field, offsetof(type, field), sizeof(((type*)0)->field), { 0.0f }, NULL, 0.0f, 0.0f, 0, (help), NULL }
// A float whose default is one of the project's settings ("character.speed"...), for all the objects that don't have
// their own.
#define SCRIPT_SETTING(type, field, setting, minimum, maximum, help) \
    { SCRIPT_PROPERTY_FLOAT, #field, offsetof(type, field), sizeof(((type*)0)->field), { 0.0f }, NULL, (minimum), (maximum), 0, (help), (setting) }
#define SCRIPT_END \
    { SCRIPT_PROPERTY_END, NULL, 0, 0, { 0.0f }, NULL, 0.0f, 0.0f, 0, NULL, NULL }

// --- Classes of scripts --------------------------------------------------------------------------------

// Two objects started, or stopped, touching. Both have to have a body.
typedef struct
{
    ObjectId other;         // it may already be destroyed, when they stop
    int begin;              // 1 : they start ; 0 : they stopped
    int is_trigger;         // one of both is a trigger : it went in or out, rather than hit
    WorldPos point;         // when a collision starts : where
    Vec3 normal;            // toward this object
    float speed;            // how fast they were getting closer, m/s
} ScriptContact;

typedef enum
{
    // It makes its own body (engine->physics.set_body()) : the inspector shows the object's collision layer with the
    // script, and doesn't let it have a rigid body as well.
    SCRIPT_MAKES_BODY = 1
} ScriptFlags;

// All callbacks are optional. `self` : the object ; `data` : the script's own, zeroed at first, but for its properties.
typedef struct
{
    const char* name;       // in the editor, and in scenes : no two classes share one
    const char* help;
    size_t data_size;
    const ScriptProperty* properties; // up to SCRIPT_END
    unsigned flags;         // ScriptFlags
    const char* always_loaded; // in a partitioned world (engine->world) : the name of a SCRIPT_BOOL that makes its object
                            // always loaded, if it's set : the player's. NULL : it goes by where it is, like the others

    void (*start)(ObjectId self, void* data);                          // once, before anything else
    void (*update)(ObjectId self, void* data, float delta_time);       // every frame : input, gameplay
    void (*fixed_update)(ObjectId self, void* data, float delta_time); // before every physics step : forces
    void (*late_update)(ObjectId self, void* data, float delta_time);  // once everything moved : the camera
    void (*contact)(ObjectId self, void* data, const ScriptContact* contact); // after the physics step
    void (*message)(ObjectId self, void* data, const char* message, void* argument); // engine->script.send()
    void (*stop)(ObjectId self, void* data);                           // the object is destroyed, or the scene ends
} ScriptClass;

// Declares a class. What finds them reads the sources : this must start its line, and the name be the only one.
#define PIRENEUS_SCRIPT(identifier) \
    PIRENEUS_SCRIPT_C const ScriptClass pireneus_script_##identifier; \
    const ScriptClass pireneus_script_##identifier

// --- Making the standalone game ------------------------------------------------------------------------

typedef enum
{
    SCRIPT_LINK_DYNAMIC,    // the scripts are a library, next to the game's executable
    SCRIPT_LINK_STATIC      // they're in the executable, itself linked for this project
} ScriptLink;

#define SCRIPT_BUILD_MAX_SCENES 64

// A standalone game about to be made : what a build script can still change. Paths are relative to the project's folder.
typedef struct
{
    const char* project;    // the project's folder, absolute
    char name[64];          // the game's, and its executable's
    char output[512];       // the folder it goes into, absolute
    char scenes[SCRIPT_BUILD_MAX_SCENES][SCENE_PATH_SIZE];
    int scene_count;
    char startup_scene[SCENE_PATH_SIZE];
    int link;               // ScriptLink
    int compress_textures;
    int window_width;
    int window_height;
    int fullscreen;
    int is_debug;           // made by a Debug build of the engine (reading only)
} ScriptBuild;

// Follows how the game is made : by the editor, or by pireneus-build. All optional.
typedef struct
{
    void (*before)(ScriptBuild* build);                             // the settings are there to be changed
    void (*scene)(ScriptBuild* build, const char* path, Scene* scene); // a scene as it will be in the game
    void (*after)(ScriptBuild* build, int succeeded);               // it's in build->output, if it succeeded
} ScriptBuildHooks;

#define PIRENEUS_BUILD_SCRIPT(identifier) \
    PIRENEUS_SCRIPT_C const ScriptBuildHooks pireneus_build_script_##identifier; \
    const ScriptBuildHooks pireneus_build_script_##identifier

// An entry of the editor's Scripts menu.
typedef struct
{
    const char* label;
    void (*run)(void);
} ScriptCommand;

#define PIRENEUS_COMMAND(identifier) \
    PIRENEUS_SCRIPT_C const ScriptCommand pireneus_command_##identifier; \
    const ScriptCommand pireneus_command_##identifier

// --- What the engine does for scripts ------------------------------------------------------------------

typedef struct
{
    void (*log)(const char* format, ...);  // like printf(), on a line of its own ; the editor shows it
    float (*time)(void);                   // seconds since the scene started, at the game's pace
    float (*time_scale)(void);
    void (*set_time_scale)(float scale);   // 1 : normal ; 0 : everything stops but update() and late_update()
    int (*in_editor)(void);                // played in the editor, rather than as a standalone game
    int (*headless)(void);                 // without a window, a picture, or sounds : a server
    const char* (*scene)(void);            // the path of the one being played
    void (*load_scene)(const char* path);  // in place of this one, after this frame ; NULL : this one again
    void (*quit)(void);                    // after this frame ; in the editor, stops playing
} ScriptGameApi;

typedef struct
{
    ObjectId (*find)(const char* name);    // the first one with that name, an active one if there is
    ObjectId (*find_from)(ObjectId object, const char* name); // the same, but first among those of the same placed scene
    ObjectId (*next)(ObjectId previous);   // each object in turn, inactive ones included : 0 for the first ; 0 : no more
    int (*exists)(ObjectId object);

    // All of an object's fields (scene/scene.h). edit() is for changing them : what's drawn follows. Where it is, and
    // its body, have functions of their own. Pointers are only good until the callback returns.
    const SceneObject* (*get)(ObjectId object); // NULL : it doesn't exist
    SceneObject* (*edit)(ObjectId object);
    Scene* (*edit_scene)(void);            // its sky, its sun

    WorldPos (*position)(ObjectId object);
    Vec3 (*rotation)(ObjectId object);     // Euler angles : R = Rz * Ry * Rx
    Vec3 (*scale)(ObjectId object);
    void (*set_position)(ObjectId object, WorldPos position); // at once, its body with it : see physics.move_to()
    void (*set_rotation)(ObjectId object, Vec3 rotation);
    void (*set_scale)(ObjectId object, Vec3 scale);
    Mat4 (*matrix)(ObjectId object, WorldPos origin); // from its space to the world's, relative to `origin`
    WorldPos (*point)(ObjectId object, Vec3 local); // one of its points, in the world
    Vec3 (*direction)(ObjectId object, Vec3 local); // one of its directions, in the world : (0, 0, -1) for its front
    void (*extent)(ObjectId object, Vec3* out_half, Vec3* out_center); // half its size, and its center from its position

    int (*is_active)(ObjectId object);
    void (*set_active)(ObjectId object, int active); // inactive : not drawn, no body, and its scripts wait

    // A new object, made of the source's fields (another object's, through get(), or your own, from defaults()),
    // active whatever the source is. Its scripts start before the next callback. NULL as a name : numbered after the
    // source's. 0 : the scene is full.
    ObjectId (*spawn)(const SceneObject* source, const char* name, WorldPos position);
    void (*defaults)(SceneObject* out_object, const char* name);
    void (*destroy)(ObjectId object);      // once every script had its turn
} ScriptObjectApi;

typedef struct
{
    // The data of an object's script, by the name of its class. NULL : it has none.
    void* (*data)(ObjectId object, const char* name);
    void* (*add)(ObjectId object, const char* name); // starts before the next callback ; NULL : there's no such class
    void (*remove)(ObjectId object, const char* name);

    // Calls the message() of every script of an object, at once ; 0 as the object : of all of them.
    void (*send)(ObjectId object, const char* message, void* argument);
} ScriptScriptApi;

typedef struct
{
    int is_2d;              // among 2D objects, rather than 3D ones
    uint32_t layers;        // the ones it meets, a bit each (1 << layer) ; 0 : all
    ObjectId ignore;        // usually the object asking
} ScriptQuery;

typedef struct
{
    ObjectId object;
    WorldPos point;
    Vec3 normal;            // out of the object
    float distance;         // from the start
} ScriptHit;

typedef struct
{
    // An object's own body is the one its Rigid Body component asks for. default_body() is that one's settings, for
    // set_body(), that gives the object another ; type SCENE_BODY_NONE if it has none.
    void (*default_body)(ObjectId object, PhysicsBodyDef* out_body);
    int (*set_body)(ObjectId object, const PhysicsBodyDef* body); // 0 on failure
    int (*body)(ObjectId object, PhysicsBodyDef* out_body); // the current one, unless it's NULL ; 0 : it has none
    void (*remove_body)(ObjectId object);

    // Kinematic bodies : there after the next step, pushing what's in the way. From fixed_update().
    void (*move_to)(ObjectId object, WorldPos position, Vec3 rotation);

    Vec3 (*velocity)(ObjectId object);
    Vec3 (*velocity_at)(ObjectId object, WorldPos point); // of a point of it, in the world
    Vec3 (*angular_velocity)(ObjectId object); // degrees per second around each axis ; 2D : Z
    void (*set_velocity)(ObjectId object, Vec3 velocity);
    void (*set_angular_velocity)(ObjectId object, Vec3 velocity);
    float (*mass)(ObjectId object);        // 0 : it isn't dynamic

    // An impulse (kg.m/s) changes the speed at once : a jump, a shot. A force (N) acts until the next step : from
    // fixed_update(), as long as it lasts. `point`, in the world : NULL for the body's center.
    void (*add_impulse)(ObjectId object, Vec3 impulse, const WorldPos* point);
    void (*add_force)(ObjectId object, Vec3 force, const WorldPos* point);
    void (*add_torque)(ObjectId object, Vec3 torque);
    void (*add_angular_impulse)(ObjectId object, Vec3 impulse);

    Vec3 (*gravity)(int is_2d);
    void (*set_gravity)(int is_2d, Vec3 gravity);
    Vec3 (*gravity_at)(WorldPos point);     // 3D : a planet's (a terrain), around it ; elsewhere, gravity(0)

    // The first object on the way of a sphere (2D : a circle), or of a ray if its radius is 0. Triggers don't count.
    int (*cast)(const ScriptQuery* query, WorldPos from, WorldPos to, float radius, ScriptHit* out_hit);
    // The objects touching a box whose corners are rounded by `radius` : a sphere, if its size is 0. Returns how many.
    int (*overlap)(const ScriptQuery* query, WorldPos center, Vec3 half, float radius, ObjectId* out_objects, int max);

    int (*find_layer)(const char* name);   // a collision layer of the project ; -1 : there's none
    uint32_t (*layers)(ObjectId object);   // the ones the object collides with, a bit each
} ScriptPhysicsApi;

// The ground of an object that has a terrain : a plain, a planet, a floating island. Points and directions are the
// world's. Changing it is for as long as the scene is played : the next time, it's as it was made.
typedef struct
{
    // Applies a brush once (TerrainBrush, in terrain/terrain.h) : digs, adds, paints... What's drawn and what collides
    // follow. Returns whether anything changed.
    int (*sculpt)(ObjectId object, const TerrainBrush* brush);

    float (*distance)(ObjectId object, WorldPos point); // to the ground : negative inside, and no more than 15 voxels
    Vec3 (*up)(ObjectId object, WorldPos point);     // away from a planet's center ; the object's +Y otherwise
    int (*raycast)(ObjectId object, WorldPos from, WorldPos to, ScriptHit* out_hit); // its ground alone : physics.cast() meets everything
    int (*layer)(ObjectId object, WorldPos point, float out_weights[TERRAIN_LAYERS]); // the one that shows the most there (TerrainLayerUse), for footsteps ; `out_weights` may be NULL. -1 : no terrain
} ScriptTerrainApi;

// The clips of models with a skeleton, or moving parts.
typedef struct
{
    // Goes on if it's already the one playing : it can be called every frame. Over `fade` seconds from the previous one.
    void (*play)(ObjectId object, const char* clip, int loop, float fade);
    void (*stop)(ObjectId object);         // back to the model as it is in its file
    const char* (*clip)(ObjectId object);  // "" : none
    float (*time)(ObjectId object);        // seconds into it
    void (*set_time)(ObjectId object, float seconds);
    void (*set_speed)(ObjectId object, float speed); // 1 : as authored ; 0 : paused ; negative : backward
    int (*finished)(ObjectId object);      // a clip that doesn't loop reached its end
    int (*clip_count)(ObjectId object);
    const char* (*clip_name)(ObjectId object, int index);
    float (*duration)(ObjectId object, const char* clip); // seconds ; 0 : it has no such clip
    // Where a part of the model (a bone...) is in the world, relative to `origin`, as last drawn. 0 : it has no such part.
    int (*node)(ObjectId object, const char* name, WorldPos origin, Mat4* out_matrix);
} ScriptAnimationApi;

typedef struct
{
    void (*set)(const SceneCamera* camera); // until another is set. From late_update(), when it follows something
    void (*get)(SceneCamera* out_camera);   // the one that's used, a script's or not
    void (*release)(void);                  // back to the scene's own
    WorldPos (*orbit)(WorldPos target, float yaw, float pitch, float distance); // around a point ; degrees around +Y, above the horizon

    // Between the world and the image, in pixels from its top left corner : the last one drawn.
    void (*size)(float* out_width, float* out_height);
    int (*to_screen)(WorldPos point, float* out_x, float* out_y); // 0 : it's behind the camera
    void (*ray)(float x, float y, WorldPos* out_origin, Vec3* out_direction);
} ScriptCameraApi;

typedef enum
{
    SCRIPT_SOUND_LOOP = 1,
    SCRIPT_SOUND_MUSIC = 2, // at the music's volume, rather than the sounds'
    SCRIPT_SOUND_3D = 4     // from where its object is
} ScriptSoundFlags;

typedef struct
{
    SoundId (*play)(ObjectId object, const char* path, float volume, unsigned flags); // `object` : 0 if it's not 3D
    void (*stop)(SoundId sound);
    int (*is_playing)(SoundId sound);
    SoundId (*object_sound)(ObjectId object); // the one its Audio Source component started
    void (*set_volumes)(float master, float music, float sounds);
} ScriptAudioApi;

// Nothing is held while the editor's game view doesn't have the player's input.
typedef struct
{
    int (*key_down)(Scancode key);         // by its place on the keyboard : SCANCODE_W is Z on a French one
    int (*key_pressed)(Scancode key);      // since the last frame
    int (*key_released)(Scancode key);
    const char* (*key_label)(Scancode key); // what's written on it

    int (*mouse_down)(MouseButton button);
    int (*mouse_pressed)(MouseButton button);
    int (*mouse_released)(MouseButton button);
    void (*mouse_motion)(float* out_x, float* out_y);   // pixels since the last frame ; +Y down
    void (*mouse_position)(float* out_x, float* out_y); // in the image, like camera.to_screen()
    float (*mouse_wheel)(void);            // notches since the last frame ; positive : away from the player

    // Hides the mouse, and keeps it in the window : for a camera turning with it. Escape gives it back to the player,
    // and takes it again.
    void (*capture_mouse)(int capture);
} ScriptInputApi;

// A partitioned world (docs/World-Partition.md) : only what's near is in the scene. Objects come when one of its sources
// gets near them, and leave when they're all far ; then, their handles are no longer valid.
//
// Without a source, it's loaded around the camera. A game with several players, or a server, has one for each.
typedef struct
{
    int (*is_partitioned)(void);           // 0 : the whole scene is there, and the rest of this does nothing

    // The world is loaded around that object : a player. `distance`, in meters, in place of the scene's ; 0 : that one.
    void (*set_source)(ObjectId object, float distance);
    void (*remove_source)(ObjectId object);

    // Whether what's around there is in the scene : before moving a player far away, for instance.
    int (*is_loaded)(WorldPos position);

    // The world's own number for an object : the same each time it comes back, and on every computer that runs the game.
    // 0 : a script made it. find() : 0 if it isn't there now.
    uint32_t (*id)(ObjectId object);
    ObjectId (*find)(uint32_t id);
} ScriptWorldApi;

typedef struct
{
    // From the editor : makes the standalone game, like its Build Game panel, into `output` (NULL : the project's own
    // choice). It goes on in the background. 0 : it can't, or not here.
    int (*start)(const char* output, ScriptLink link);

    // From a build script's before(). Paths are relative to the project's folder. 0 on failure.
    int (*add_scene)(ScriptBuild* build, const char* path);
    int (*add_asset)(ScriptBuild* build, const char* path); // what only scripts know of : nothing in the scenes uses it
    int (*add_file)(ScriptBuild* build, const char* source, const char* destination); // copied next to the game
} ScriptBuildApi;

typedef struct
{
    ScriptGameApi game;
    ScriptObjectApi object;
    ScriptScriptApi script;
    ScriptPhysicsApi physics;
    ScriptTerrainApi terrain;
    ScriptAnimationApi animation;
    ScriptCameraApi camera;
    ScriptAudioApi audio;
    ScriptInputApi input;
    ScriptWorldApi world;
    ScriptBuildApi build;
} ScriptEngine;

// Set before any script runs.
extern const ScriptEngine* engine;

// --- Libraries of scripts ------------------------------------------------------------------------------
// The build writes this part (cmake/pireneus_scripts.cmake) : scripts have nothing to do with it.

typedef struct
{
    int version;            // PIRENEUS_SCRIPT_VERSION
    uint32_t layout;        // PIRENEUS_SCRIPT_LAYOUT
    const ScriptClass* const* classes; // each list ends with NULL
    const ScriptBuildHooks* const* build_scripts;
    const ScriptCommand* const* commands;
} ScriptLibrary;

// The size of what both sides share.
#define PIRENEUS_SCRIPT_LAYOUT \
    ((uint32_t)(sizeof(Scene) * 31u + sizeof(SceneObject) * 17u + sizeof(ScriptEngine) * 13u + sizeof(ScriptClass) * 7u + \
        sizeof(ScriptProperty) * 5u + sizeof(ScriptBuild) * 3u + sizeof(PhysicsBodyDef) + sizeof(SceneCamera) + \
        sizeof(TerrainBrush)))

typedef const ScriptLibrary* (*ScriptLibraryMain)(const ScriptEngine* engine);
#define PIRENEUS_SCRIPT_MAIN_NAME "pireneus_scripts_main"

#ifdef __cplusplus
}
#define PIRENEUS_SCRIPT_C extern "C"
#else
#define PIRENEUS_SCRIPT_C extern
#endif

#endif // _PIRENEUS_SCRIPT_H_
