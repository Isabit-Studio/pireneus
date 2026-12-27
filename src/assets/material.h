#ifndef _MATERIAL_H_
#define _MATERIAL_H_

#ifdef __cplusplus
extern "C" {
#endif

// The assets made in the editor rather than imported, each a small JSON file :
// - a material (.material) : a surface's look, for the 3D renderer (render3d.h's PbrMaterial, with its
//   textures by path) ;
// - a physics material (.physmat) : how a body slides, bounces, and weighs.
//
// Paths here are absolute ; asset_database.h loads and caches them by asset path.

#define MATERIAL_EXTENSION ".material"
#define PHYSICS_MATERIAL_EXTENSION ".physmat"
#define MATERIAL_PATH_SIZE 192

typedef struct
{
    float base_color[4];     // each factor multiplies its texture, if there's one
    float emissive[3];
    float metallic;
    float roughness;
    float normal_scale;
    float occlusion_strength;
    float alpha_cutoff;      // 0 : opaque
    int normal_y_down;       // the normal map's green points down (DirectX's convention) ; else up
    float uv_scale[2];
    float uv_offset[2];

    // Asset paths ; "" : none.
    char albedo_texture[MATERIAL_PATH_SIZE];
    char normal_texture[MATERIAL_PATH_SIZE];
    char metallic_roughness_texture[MATERIAL_PATH_SIZE]; // G = roughness, B = metallic
    char emissive_texture[MATERIAL_PATH_SIZE];
    char occlusion_texture[MATERIAL_PATH_SIZE];
} MaterialAsset;

typedef struct
{
    float density;
    float friction;
    float restitution;
} PhysicsMaterial;

void material_default(MaterialAsset* out_material);
int material_load(MaterialAsset* out_material, const char* path); // 0 on failure ; what the file leaves out is the default
int material_save(const MaterialAsset* material, const char* path); // 0 on failure

void physics_material_default(PhysicsMaterial* out_material);
int physics_material_load(PhysicsMaterial* out_material, const char* path);
int physics_material_save(const PhysicsMaterial* material, const char* path);

#ifdef __cplusplus
}
#endif

#endif // _MATERIAL_H_
