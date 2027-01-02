// The view of the scene : its camera, its mouse and keyboard, the assets dropped into it, and what's drawn over it.
//
// The 3D scene is drawn by the engine across the whole window. On top of it, a full-window, transparent
// ImGui window ("viewport") hosts everything that interacts with the 3D view : ImGuizmo needs a real
// window's draw list, and that window also receives the camera/picking mouse input.
//
// Controls, over the viewport (positional keys named after their QWERTY position) :
//   Left click              select (Ctrl : add / remove ; drag on nothing : box selection)
//   Right drag              fly (noclip) : mouse look, W/S forward/backward, A/D left/right,
//                           Q/E down/up, Shift faster, wheel = flying speed
//   Alt + left drag         orbit                   Middle drag    pan
//   Mouse wheel             zoom                    F              focus the selection
//   1 2 3 4 5               vertices / edges / faces / meshes / objects
//   T / R / E               move / rotate / scale gizmo
//   Shift + B, Shift + X    block tool, clipping tool (Enter applies, Escape cancels)
//   [ / ]                   finer / coarser grid
//   Shift (while dragging)  objects : snap ; meshes : clone ; faces, edges : extrude
//   Delete, Ctrl+D          delete / duplicate the selection
//   H, Shift + H, U         hide the selection, hide the rest, show everything
//   Ctrl+Z / Ctrl+Y         undo / redo             Ctrl+S         save
//   Ctrl+P                  play / stop
//
// In play mode : click the view to give the game the keyboard and the mouse, Escape to take them back.

#include "editor.h"

#include "assets/builtin_materials.h"
#include "platforms/platforms_input.h"
#include "scene/scene_runtime.h"
#include "scene/scene_terrain.h"

// Positional key bindings (scancodes : physical positions, named after US QWERTY). Swap these to
// rebind ; the UI hints show whatever these keys are labeled on the current layout.
#define KEY_FLY_FORWARD SCANCODE_W   // AZERTY : Z
#define KEY_FLY_BACKWARD SCANCODE_S  // AZERTY : S
#define KEY_FLY_LEFT SCANCODE_A      // AZERTY : Q
#define KEY_FLY_RIGHT SCANCODE_D     // AZERTY : D
#define KEY_FLY_DOWN SCANCODE_Q      // AZERTY : A
#define KEY_FLY_UP SCANCODE_E        // AZERTY : E
#define KEY_FLY_FAST SCANCODE_LSHIFT

#define FLY_LOOK_SENSITIVITY 0.005f // radians per pixel
#define FLY_FAST_MULTIPLIER 4.0f
#define MAX_DISTANCE 10000.0f        // meters : around a whole planet

bool editor_show_grid = true;
bool editor_view_2d;

#define MAX_CAMERA_DISTANCE 5000.0f // from what it orbits
#define MAX_FLY_SPEED 2000.0f       // meters per second

typedef struct
{
    WorldPos target;
    float yaw;      // radians, around +Y
    float pitch;    // radians, above the horizon
    float distance;
} OrbitCamera;

static OrbitCamera camera = { { 0.0, 0.5, 0.0 }, 0.75f, 0.45f, 12.0f };

typedef enum
{
    CAMERA_DRAG_NONE,
    CAMERA_DRAG_ORBIT,
    CAMERA_DRAG_PAN,
    CAMERA_DRAG_FLY
} CameraDrag;

static CameraDrag camera_drag;
static float fly_speed = 5.0f;

static SceneView frame_view;
static WorldPos view_origin; // it follows the camera
static ImVec2 view_min;  // what the panels leave free of the window
static ImVec2 view_size;

// --- Camera -----------------------------------------------------------------------------------

void editor_reset_view(void)
{
    camera.target = world_pos(0.0, editor_view_2d ? 0.0 : 0.5, 0.0);
    camera.yaw = 0.75f;
    camera.pitch = 0.45f;
    camera.distance = 12.0f;
    camera_drag = CAMERA_DRAG_NONE;
}

void editor_store_view(Scene* scene)
{
    scene->has_view = 1;
    world_to_array(camera.target, scene->view_target);
    scene->view_yaw = camera.yaw;
    scene->view_pitch = camera.pitch;
    scene->view_distance = camera.distance;
}

void editor_apply_view(const Scene* scene)
{
    if (scene->has_view)
    {
        camera.target = world_from_array(scene->view_target);
        camera.yaw = scene->view_yaw;
        camera.pitch = scene->view_pitch;
        camera.distance = SDL_max(0.05f, scene->view_distance);
    }
}

void editor_drop_point(double out[3])
{
    out[0] = camera.target.x;
    out[1] = editor_view_2d ? camera.target.y : 0.0;
    out[2] = editor_view_2d ? 0.0 : camera.target.z;
}

static WorldPos camera_eye(void)
{
    if (editor_view_2d)
    {
        return world_pos(camera.target.x, camera.target.y, 50.0);
    }

    return scene_view_orbit(camera.target, camera.yaw, camera.pitch, camera.distance);
}

void editor_focus_on(const float bounds[6])
{
    camera.target = editor_to_world(vec3((bounds[0] + bounds[3]) * 0.5f, (bounds[1] + bounds[4]) * 0.5f, (bounds[2] + bounds[5]) * 0.5f));

    float radius = 0.5f * vec3_length(vec3(bounds[3] - bounds[0], bounds[4] - bounds[1], bounds[5] - bounds[2]));
    camera.distance = SDL_clamp(radius * 2.8f, 2.0f, MAX_CAMERA_DISTANCE);
}

void editor_focus_selected(void)
{
    editor_fix_selection();

    float world[6] = { 1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f };
    int found = 0;

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];

        if (!object->selected)
        {
            continue;
        }

        float local[6];
        editor_object_bounds(object, local);
        Mat4 matrix = editor_object_matrix(object);

        for (int c = 0; c < 8; c++)
        {
            float p[4];
            mat4_transform(matrix, local[(c & 1) ? 3 : 0], local[(c & 2) ? 4 : 1], local[(c & 4) ? 5 : 2], 1.0f, p);

            for (int axis = 0; axis < 3; axis++)
            {
                world[axis] = SDL_min(world[axis], p[axis]);
                world[axis + 3] = SDL_max(world[axis + 3], p[axis]);
            }
        }

        found = 1;
    }

    if (found)
    {
        editor_focus_on(world);
    }
}

bool editor_camera_dragging(void)
{
    return camera_drag != CAMERA_DRAG_NONE;
}

bool editor_camera_flying(void)
{
    return camera_drag == CAMERA_DRAG_FLY;
}

const SceneView* editor_camera(void)
{
    return &frame_view;
}

WorldPos editor_view_origin(void)
{
    return view_origin;
}

WorldPos editor_to_world(Vec3 point)
{
    return world_add(view_origin, point);
}

Mat4 editor_object_matrix(const SceneObject* object)
{
    return scene_object_matrix(object, view_origin);
}

void editor_set_view_rect(ImVec2 min, ImVec2 size)
{
    view_min = min;
    view_size = size;
}

void editor_view_rect(ImVec2* out_min, ImVec2* out_size)
{
    *out_min = view_min;
    *out_size = view_size;
}

void editor_update_view(void)
{
    ImVec2 display = ImGui::GetIO().DisplaySize;
    const float area[4] = { view_min.x, view_min.y, view_size.x, view_size.y };
    SceneCamera scene_camera = {};

    if (!editor_is_playing() || !scene_runtime_camera(&scene_camera))
    {
        SDL_zero(scene_camera);
        scene_camera.eye = camera_eye();
        scene_camera.target = camera.target;
        scene_camera.orthographic = editor_view_2d;
        scene_camera.half_height = camera.distance * 0.5f;
        scene_camera.view_distance = SDL_max(editor_scene.partition.view_distance, camera.distance * 4.0f);
        scene_camera.view_distance = SDL_max(scene_camera.view_distance, scene_terrain_view_distance(&editor_scene, scene_camera.eye));
    }

    // The gizmo keeps where it is for as long as it's held : not then.
    WorldPos previous = view_origin;

    if (!ImGuizmo::IsUsing() && world_follow_origin(&view_origin, scene_camera.eye))
    {
        level_editor_move_origin(world_sub(previous, view_origin));
    }

    scene_view_compute(&frame_view, &scene_camera, view_origin, area, display.x, display.y);
}

void editor_mouse_ray(const SceneView* matrices, ImVec2 point, Vec3* out_origin, Vec3* out_direction)
{
    ImVec2 display = ImGui::GetIO().DisplaySize;
    Mat4 inverse = mat4_inverse(matrices->view_projection);
    float ndc_x = point.x / SDL_max(1.0f, display.x) * 2.0f - 1.0f;
    float ndc_y = 1.0f - point.y / SDL_max(1.0f, display.y) * 2.0f;

    float near_point[4];
    float far_point[4];
    mat4_transform(inverse, ndc_x, ndc_y, 0.0f, 1.0f, near_point);
    mat4_transform(inverse, ndc_x, ndc_y, 1.0f, 1.0f, far_point);

    Vec3 origin = vec3(near_point[0] / near_point[3], near_point[1] / near_point[3], near_point[2] / near_point[3]);
    Vec3 target = vec3(far_point[0] / far_point[3], far_point[1] / far_point[3], far_point[2] / far_point[3]);

    *out_origin = origin;
    *out_direction = vec3_sub(target, origin);
}

// --- Input and overlays -----------------------------------------------------------------------

static void viewport_camera_input(bool hovered)
{
    ImGuiIO& io = ImGui::GetIO();

    if (editor_view_2d)
    {
        // Flat view : right or middle drag pans, the wheel zooms.
        if (camera_drag == CAMERA_DRAG_NONE && hovered)
        {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) || ImGui::IsMouseClicked(ImGuiMouseButton_Middle))
            {
                camera_drag = CAMERA_DRAG_PAN;
            }

            if (io.MouseWheel != 0.0f)
            {
                camera.distance = SDL_clamp(camera.distance * SDL_powf(0.88f, io.MouseWheel), 1.0f, MAX_CAMERA_DISTANCE);
            }
        }

        if (camera_drag == CAMERA_DRAG_PAN)
        {
            float speed = camera.distance / SDL_max(1.0f, view_size.y);
            camera.target.x -= io.MouseDelta.x * speed;
            camera.target.y += io.MouseDelta.y * speed;

            if (!ImGui::IsMouseDown(ImGuiMouseButton_Right) && !ImGui::IsMouseDown(ImGuiMouseButton_Middle))
            {
                camera_drag = CAMERA_DRAG_NONE;
            }
        }

        return;
    }

    if (camera_drag == CAMERA_DRAG_NONE && hovered)
    {
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        {
            camera_drag = CAMERA_DRAG_FLY;
        }
        else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && io.KeyAlt)
        {
            camera_drag = CAMERA_DRAG_ORBIT;
        }
        else if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle))
        {
            camera_drag = CAMERA_DRAG_PAN;
        }

        if (io.MouseWheel != 0.0f && camera_drag != CAMERA_DRAG_FLY)
        {
            camera.distance = SDL_clamp(camera.distance * SDL_powf(0.88f, io.MouseWheel), 0.5f, MAX_CAMERA_DISTANCE);
        }
    }

    if (camera_drag == CAMERA_DRAG_FLY)
    {
        // Noclip : the camera turns in place (mouse look) and moves freely, through everything.
        // The orbit camera's state is kept consistent throughout : looking around re-places the
        // orbit target in front of the eye, and moving translates eye and target together, so
        // orbiting/panning/zooming afterwards picks up exactly where flying left off.
        WorldPos eye = camera_eye();

        camera.yaw -= io.MouseDelta.x * FLY_LOOK_SENSITIVITY;
        camera.pitch = SDL_clamp(camera.pitch + io.MouseDelta.y * FLY_LOOK_SENSITIVITY, -1.5f, 1.5f);

        Vec3 offset = vec3(SDL_cosf(camera.pitch) * SDL_sinf(camera.yaw), SDL_sinf(camera.pitch), SDL_cosf(camera.pitch) * SDL_cosf(camera.yaw));
        Vec3 forward = vec3_scale(offset, -1.0f); // the eye looks at the target, opposite to the target->eye offset
        Vec3 right = vec3_normalize(vec3_cross(forward, vec3(0.0f, 1.0f, 0.0f)));
        Vec3 up = vec3(0.0f, 1.0f, 0.0f);

        float axis_forward = (float)(input_is_key_down(KEY_FLY_FORWARD) - input_is_key_down(KEY_FLY_BACKWARD));
        float axis_right = (float)(input_is_key_down(KEY_FLY_RIGHT) - input_is_key_down(KEY_FLY_LEFT));
        float axis_up = (float)(input_is_key_down(KEY_FLY_UP) - input_is_key_down(KEY_FLY_DOWN));

        Vec3 move = vec3_add(vec3_add(vec3_scale(forward, axis_forward), vec3_scale(right, axis_right)), vec3_scale(up, axis_up));

        if (io.MouseWheel != 0.0f)
        {
            fly_speed = SDL_clamp(fly_speed * SDL_powf(1.2f, io.MouseWheel), 0.25f, MAX_FLY_SPEED);
        }

        float speed = fly_speed * (input_is_key_down(KEY_FLY_FAST) ? FLY_FAST_MULTIPLIER : 1.0f);

        if (vec3_length(move) > 0.0f)
        {
            eye = world_add(eye, vec3_scale(vec3_normalize(move), speed * io.DeltaTime));
        }

        camera.target = world_add(eye, vec3_scale(forward, camera.distance));

        if (!ImGui::IsMouseDown(ImGuiMouseButton_Right))
        {
            camera_drag = CAMERA_DRAG_NONE;
        }
    }
    else if (camera_drag == CAMERA_DRAG_ORBIT)
    {
        camera.yaw -= io.MouseDelta.x * 0.008f;
        camera.pitch = SDL_clamp(camera.pitch + io.MouseDelta.y * 0.008f, -1.5f, 1.5f);

        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            camera_drag = CAMERA_DRAG_NONE;
        }
    }
    else if (camera_drag == CAMERA_DRAG_PAN)
    {
        // Move the orbit target in the camera's screen plane, proportionally to the distance, so
        // the point under the cursor roughly follows it.
        Vec3 forward = vec3_normalize(world_sub(camera.target, camera_eye()));
        Vec3 right = vec3_normalize(vec3_cross(forward, vec3(0.0f, 1.0f, 0.0f)));
        Vec3 up = vec3_cross(right, forward);
        float speed = camera.distance * 0.0015f;

        camera.target = world_add(camera.target, vec3_scale(right, -io.MouseDelta.x * speed));
        camera.target = world_add(camera.target, vec3_scale(up, io.MouseDelta.y * speed));

        if (!ImGui::IsMouseDown(ImGuiMouseButton_Middle))
        {
            camera_drag = CAMERA_DRAG_NONE;
        }
    }
}

// A scene dropped onto the view : asks what for.
static char dropped_scene[ASSET_PATH_SIZE];
static WorldPos dropped_at;

static void draw_dropped_scene(void)
{
    if (!ImGui::BeginPopup("##dropped_scene"))
    {
        return;
    }

    if (ImGui::MenuItem(ICON_SHAPES "  Place it here"))
    {
        SceneObject* object = editor_add_placed_scene(dropped_scene);

        if (object)
        {
            object->position[0] = dropped_at.x;
            object->position[editor_view_2d ? 1 : 2] = editor_view_2d ? dropped_at.y : dropped_at.z;
        }
    }

    if (ImGui::MenuItem(ICON_FOLDER_OPEN "  Open it"))
    {
        editor_load_scene(dropped_scene);
    }

    ImGui::EndPopup();
}

// An asset dropped onto the view.
static void handle_viewport_drop(const SceneView* matrices)
{
    const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(ASSET_DRAG_TYPE);

    if (!payload)
    {
        return;
    }

    const char* path = (const char*)payload->Data;
    AssetType type = ASSET_OTHER;
    bool builtin_material = asset_find_builtin_material(path) != NULL;

    for (int i = 0; i < asset_database_count(); i++)
    {
        if (SDL_strcmp(asset_database_get(i)->path, path) == 0)
        {
            type = asset_database_get(i)->type;
        }
    }

    if (builtin_material)
    {
        type = ASSET_TEXTURE;
    }

    // Where the mouse points at on the ground (or the XY plane in 2D).
    Vec3 a;
    Vec3 direction;
    editor_mouse_ray(matrices, ImGui::GetIO().MousePos, &a, &direction);
    Vec3 b = vec3_add(a, direction);
    WorldPos hit = camera.target;

    float plane = -(float)(editor_view_2d ? view_origin.z : view_origin.y); // the world's zero
    float denominator = editor_view_2d ? b.z - a.z : b.y - a.y;

    if (SDL_fabsf(denominator) > 1e-6f)
    {
        float t = (plane - (editor_view_2d ? a.z : a.y)) / denominator;

        if (t > 0.0f && t < 1.0f)
        {
            hit = editor_to_world(vec3_add(a, vec3_scale(vec3_sub(b, a), t)));
        }
    }

    // Or on a terrain, which is rarely at that height.
    float ground_t = 0.0f;
    int ground = editor_view_2d ? -1 : editor_raycast(a, direction, RAYCAST_ALL, &ground_t, NULL);
    hit.y = editor_view_2d ? hit.y : 0.0f;

    if (ground >= 0 && editor_scene.objects[ground].terrain[0])
    {
        hit = editor_to_world(vec3_add(a, vec3_scale(direction, ground_t)));
    }

    const char* file_name = SDL_strrchr(path, '/');
    file_name = file_name ? file_name + 1 : path;

    SceneObject* object = NULL;

    switch (type)
    {
    case ASSET_MODEL:
        object = editor_add_model(path, file_name);

        if (object)
        {
            object->position[0] = hit.x;
            object->position[1] += hit.y;
            object->position[2] = hit.z;
        }

        break;

    case ASSET_TERRAIN:
        editor_add_terrain(path);
        break;

    case ASSET_PHYSICS_MATERIAL:
    {
        int target = editor_raycast(a, direction, RAYCAST_ALL, NULL, NULL);

        if (target >= 0 && !editor_scene.objects[target].scene[0] && !editor_script_makes_body(&editor_scene.objects[target]))
        {
            editor_begin_edit();
            SceneObject* body = &editor_scene.objects[target];
            SDL_snprintf(body->physics_material, sizeof(body->physics_material), "%s", path);

            if (body->body_type == SCENE_BODY_NONE)
            {
                body->body_type = SCENE_BODY_STATIC;
            }

            editor_select_object(target, SELECT_REPLACE);
            editor_set_status("Physics material : %s", file_name);
        }

        break;
    }

    case ASSET_SPRITE:
    case ASSET_TEXTURE:
    case ASSET_MATERIAL:
        if (type == ASSET_MATERIAL || (type == ASSET_TEXTURE && (!editor_view_2d || builtin_material)))
        {
            // A texture or a material dropped on a mesh's face becomes its material (or the selected faces',
            // if it's one of them) ; on another 3D object, its albedo, or its material.
            int face = -1;
            int target = editor_raycast(a, direction, RAYCAST_ALL, NULL, &face);

            if (target >= 0 && editor_scene.objects[target].mesh && face >= 0)
            {
                editor_begin_edit();
                SceneObject* surface = &editor_scene.objects[target];
                EditMesh* mesh = editor_writable_mesh(surface);
                int material = edit_mesh_material(mesh, path);
                bool to_selection = mesh->faces[face].selected != 0;

                for (int f = 0; f < mesh->face_count; f++)
                {
                    if (f == face || (to_selection && mesh->faces[f].selected))
                    {
                        mesh->faces[f].style.material = material;
                    }
                }

                edit_mesh_touch(mesh);
                SDL_snprintf(editor_active_material, sizeof(editor_active_material), "%s", path);
                editor_set_status("Material : %s", file_name);
            }
            else if (target >= 0 && editor_scene.objects[target].scene[0])
            {
                editor_set_status("That's a part of '%s' : open it to change it.", editor_scene.objects[target].scene);
            }
            else if (target >= 0 && type == ASSET_MATERIAL && !editor_scene.objects[target].model[0])
            {
                editor_set_status("Only models and meshes have a material.");
            }
            else if (target >= 0)
            {
                editor_begin_edit();
                SceneObject* surface = &editor_scene.objects[target];
                surface->override_material = 1;

                if (type == ASSET_MATERIAL)
                {
                    SDL_snprintf(surface->material, sizeof(surface->material), "%s", path);
                }
                else
                {
                    surface->material[0] = '\0'; // it would hide the texture
                    SDL_snprintf(surface->albedo_texture, sizeof(surface->albedo_texture), "%s", path);
                }

                editor_select_object(target, SELECT_REPLACE);
            }

            break;
        }

        object = editor_add_sprite(path);

        if (object)
        {
            object->position[0] = hit.x;
            object->position[1] = editor_view_2d ? hit.y : object->position[1];
        }

        break;

    case ASSET_TILEMAP:
        object = editor_add_tilemap(path);

        if (object)
        {
            object->position[0] = hit.x;
            object->position[1] = editor_view_2d ? hit.y : object->position[1];
        }

        break;

    case ASSET_AUDIO:
        object = editor_add_object(file_name);

        if (object)
        {
            SDL_snprintf(object->audio, sizeof(object->audio), "%s", path);
            object->audio_autoplay = 1;
            object->position[0] = hit.x;
            object->position[2] = hit.z;
        }

        break;

    case ASSET_SKYBOX:
        editor_begin_edit();
        SDL_snprintf(editor_scene.skybox, sizeof(editor_scene.skybox), "%s", path);
        editor_set_status("Skybox : %s", file_name);
        break;

    case ASSET_SCENE:
        SDL_snprintf(dropped_scene, sizeof(dropped_scene), "%s", path);
        dropped_at = hit;
        ImGui::OpenPopup(ImGui::GetID("##dropped_scene"));
        break;

    default:
        break;
    }
}

static bool to_screen(const SceneView* matrices, Vec3 p, ImVec2* out)
{
    ImVec2 display = ImGui::GetIO().DisplaySize;
    float clip[4];
    mat4_transform(matrices->view_projection, p.x, p.y, p.z, 1.0f, clip);

    if (clip[3] <= 1e-4f)
    {
        return false;
    }

    *out = ImVec2((clip[0] / clip[3] * 0.5f + 0.5f) * display.x, (0.5f - clip[1] / clip[3] * 0.5f) * display.y);
    return true;
}

// A line of the world, cut where it goes behind the camera.
static void draw_world_line(ImDrawList* draw_list, const SceneView* matrices, Vec3 a, Vec3 b, ImU32 color)
{
    float ca[4], cb[4];
    mat4_transform(matrices->view_projection, a.x, a.y, a.z, 1.0f, ca);
    mat4_transform(matrices->view_projection, b.x, b.y, b.z, 1.0f, cb);
    const float near_w = 0.01f;

    if (ca[3] < near_w && cb[3] < near_w)
    {
        return;
    }

    if (ca[3] < near_w || cb[3] < near_w)
    {
        Vec3 cut = vec3_add(a, vec3_scale(vec3_sub(b, a), (near_w - ca[3]) / (cb[3] - ca[3])));

        if (ca[3] < near_w)
        {
            a = cut;
        }
        else
        {
            b = cut;
        }
    }

    ImVec2 from, to;

    if (to_screen(matrices, a, &from) && to_screen(matrices, b, &to))
    {
        draw_list->AddLine(from, to, color, 1.5f);
    }
}

void editor_draw_box(ImDrawList* draw_list, const SceneView* matrices, Mat4 matrix, const float box[6], ImU32 color)
{
    Vec3 corners[8];

    for (int c = 0; c < 8; c++)
    {
        float p[4];
        mat4_transform(matrix, box[(c & 1) ? 3 : 0], box[(c & 2) ? 4 : 1], box[(c & 4) ? 5 : 2], 1.0f, p);
        corners[c] = vec3(p[0], p[1], p[2]);
    }

    for (int c = 0; c < 8; c++)
    {
        for (int axis = 0; axis < 3; axis++)
        {
            if (!(c & (1 << axis)))
            {
                draw_world_line(draw_list, matrices, corners[c], corners[c | (1 << axis)], color);
            }
        }
    }
}

// The selected probe volumes' boxes : a local one's own, what the others hold.
static void draw_probe_volumes(ImDrawList* draw_list, const SceneView* matrices)
{
    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];

        if (object->probe_volume == SCENE_PROBE_VOLUME_NONE || !object->selected || editor_object_hidden(object))
        {
            continue;
        }

        const float* size = object->probe_volume_size;
        float box[6] = { size[0] * -0.5f, size[1] * -0.5f, size[2] * -0.5f, size[0] * 0.5f, size[1] * 0.5f, size[2] * 0.5f };
        Mat4 matrix = editor_object_matrix(object);

        if (object->probe_volume != SCENE_PROBE_VOLUME_LOCAL)
        {
            if (!lighting_probe_volume_bounds(object->probe_volume, box))
            {
                continue;
            }

            // In the world : as what's baked is.
            matrix = mat4_identity();
            matrix.m[3] = -(float)view_origin.x;
            matrix.m[7] = -(float)view_origin.y;
            matrix.m[11] = -(float)view_origin.z;
        }

        editor_draw_box(draw_list, matrices, matrix, box, IM_COL32(150, 255, 140, 200));
    }
}

// Lights have nothing to draw : an icon in their color, and for the selected ones their reach.
static void draw_light_icons(ImDrawList* draw_list, const SceneView* matrices)
{
    draw_list->PushClipRect(view_min, ImVec2(view_min.x + view_size.x, view_min.y + view_size.y), true);
    draw_probe_volumes(draw_list, matrices);

    for (int i = 0; i < editor_scene.count; i++)
    {
        const SceneObject* object = &editor_scene.objects[i];

        if ((object->light_type == SCENE_LIGHT_NONE && !object->reflection_probe && !object->probe_volume) || editor_object_hidden(object))
        {
            continue;
        }

        Mat4 matrix = editor_object_matrix(object);
        Vec3 position = vec3(matrix.m[3], matrix.m[7], matrix.m[11]);
        ImVec2 center;

        if (!to_screen(matrices, position, &center))
        {
            continue;
        }

        // A reflection probe : a sphere icon, and its box when selected. A probe volume : a grid.
        if (object->light_type == SCENE_LIGHT_NONE)
        {
            const char* probe_icon = object->reflection_probe ? ICON_GLOBE : ICON_GRID;
            ImU32 probe_color = object->reflection_probe ? IM_COL32(170, 220, 255, 255) : IM_COL32(170, 255, 160, 255);

            if (object->reflection_probe && object->selected)
            {
                static const int edges[12][2] = { { 0, 1 }, { 2, 3 }, { 4, 5 }, { 6, 7 }, { 0, 2 }, { 1, 3 }, { 4, 6 }, { 5, 7 }, { 0, 4 }, { 1, 5 }, { 2, 6 }, { 3, 7 } };
                ImVec2 corners[8];
                bool visible = true;

                for (int c = 0; c < 8 && visible; c++)
                {
                    Vec3 offset = vec3(((c & 1) ? 0.5f : -0.5f) * object->probe_box[0], ((c & 2) ? 0.5f : -0.5f) * object->probe_box[1],
                        ((c & 4) ? 0.5f : -0.5f) * object->probe_box[2]);
                    visible = to_screen(matrices, vec3_add(position, offset), &corners[c]);
                }

                for (int e = 0; e < 12 && visible; e++)
                {
                    draw_list->AddLine(corners[edges[e][0]], corners[edges[e][1]], IM_COL32(120, 200, 255, 160), 1.0f);
                }
            }

            float probe_size = 22.0f;
            ImVec2 probe_text = ImGui::GetFont()->CalcTextSizeA(probe_size, FLT_MAX, 0.0f, probe_icon);
            draw_list->AddCircleFilled(center, probe_size * 0.62f, object->selected ? IM_COL32(255, 170, 40, 255) : IM_COL32(20, 20, 20, 200));
            draw_list->AddText(ImGui::GetFont(), probe_size, ImVec2(center.x - probe_text.x * 0.5f, center.y - probe_text.y * 0.5f), probe_color, probe_icon);
            continue;
        }

        const float* c = object->light_color;
        ImU32 color = IM_COL32((int)(SDL_clamp(c[0], 0.0f, 1.0f) * 255.0f), (int)(SDL_clamp(c[1], 0.0f, 1.0f) * 255.0f), (int)(SDL_clamp(c[2], 0.0f, 1.0f) * 255.0f), 255);
        ImU32 outline = object->selected ? IM_COL32(255, 170, 40, 255) : IM_COL32(20, 20, 20, 200);

        if (object->selected)
        {
            // The range, as three circles, and a spot's axis.
            for (int axis = 0; axis < 3; axis++)
            {
                ImVec2 points[48];
                int count = 0;

                for (int s = 0; s < 48; s++)
                {
                    float angle = (float)s / 48.0f * 2.0f * SDL_PI_F;
                    float a = SDL_cosf(angle) * object->light_range;
                    float b = SDL_sinf(angle) * object->light_range;
                    Vec3 offset = axis == 0 ? vec3(0.0f, a, b) : axis == 1 ? vec3(a, 0.0f, b) : vec3(a, b, 0.0f);
                    ImVec2 screen;

                    if (to_screen(matrices, vec3_add(position, offset), &screen))
                    {
                        points[count++] = screen;
                    }
                }

                if (count == 48)
                {
                    draw_list->AddPolyline(points, count, IM_COL32(255, 200, 80, 110), 1.0f, ImDrawFlags_Closed);
                }
            }

            if (object->light_type == SCENE_LIGHT_SPOT)
            {
                Vec3 down = vec3_normalize(vec3(-matrix.m[1], -matrix.m[5], -matrix.m[9]));
                ImVec2 tip;

                if (to_screen(matrices, vec3_add(position, vec3_scale(down, object->light_range)), &tip))
                {
                    draw_list->AddLine(center, tip, IM_COL32(255, 200, 80, 200), 1.5f);
                }
            }
        }

        const char* icon = object->light_type == SCENE_LIGHT_SPOT ? ICON_FLASHLIGHT : ICON_LIGHTBULB;
        float size = 22.0f;
        ImVec2 text_size = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, icon);
        ImVec2 corner(center.x - text_size.x * 0.5f, center.y - text_size.y * 0.5f);

        draw_list->AddCircleFilled(center, size * 0.62f, outline);
        draw_list->AddText(ImGui::GetFont(), size, corner, color, icon);
    }

    draw_list->PopClipRect();
}

void editor_draw_viewport(void)
{
    const SceneView* matrices = &frame_view;
    ImGuiIO& io = ImGui::GetIO();

    // Full window, transparent, always behind the panels : hosts the gizmo and the 3D view's input.
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin("##viewport", NULL,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::PopStyleVar();

    bool hovered = ImGui::IsWindowHovered();
    ImDrawList* draw_list = ImGui::GetWindowDrawList();

    // Assets dropped onto the free area of the window.
    ImRect drop_area(view_min, ImVec2(view_min.x + view_size.x, view_min.y + view_size.y));

    if (ImGui::BeginDragDropTargetCustom(drop_area, ImGui::GetID("##viewport_drop")))
    {
        handle_viewport_drop(matrices);
        ImGui::EndDragDropTarget();
    }

    draw_dropped_scene();

    if (editor_is_playing())
    {
        // Click to give the game the mouse and keyboard ; Escape takes them back, or a click elsewhere if it left the
        // mouse free.
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && (editor_game_has_input() ? !hovered && !scene_runtime_wants_mouse() : hovered))
        {
            editor_give_input(!editor_game_has_input());
        }

        if (editor_game_has_input() && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            editor_give_input(false);
        }

        if (!editor_game_has_input())
        {
            const char* hint = "Click to play  -  Escape to release";
            ImVec2 size = ImGui::CalcTextSize(hint);
            ImVec2 position(view_min.x + (view_size.x - size.x) * 0.5f, view_min.y + 12.0f);
            draw_list->AddRectFilled(ImVec2(position.x - 8, position.y - 4), ImVec2(position.x + size.x + 8, position.y + size.y + 4), IM_COL32(0, 0, 0, 160), 4.0f);
            draw_list->AddText(position, IM_COL32(255, 255, 255, 230), hint);
        }

        editor_draw_world_overlay(draw_list, matrices);
        render_debug_draw_legend(draw_list, view_min, view_size);
        ImGui::End();
        return;
    }

    render_debug_draw_legend(draw_list, view_min, view_size);
    draw_light_icons(draw_list, matrices);
    editor_draw_world_overlay(draw_list, matrices);

    ImGuizmo::SetDrawlist(draw_list);
    ImGuizmo::SetRect(0.0f, 0.0f, io.DisplaySize.x, io.DisplaySize.y);
    ImGuizmo::SetOrthographic(matrices->orthographic);

    // Grid, selection, gizmos, tools : the level editor's, or the tilemap or terrain editor's. The camera gets the mouse when it's free.
    bool free_mouse = tilemap_editing() ? tilemap_viewport(matrices, hovered) : terrain_editing() ? terrain_viewport(matrices, hovered) :
        level_viewport(matrices, hovered);

    if (free_mouse || camera_drag == CAMERA_DRAG_FLY)
    {
        viewport_camera_input(hovered);
    }

    ImGui::End();
}
