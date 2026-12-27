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
// Found by asset path with assets_material() and assets_physics_material() (assets/assets.h) ; their files are the
// editor's to read and write (editor/authoring/assets/material_file.h).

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

int material_is_asset(const char* path); // a material asset's path, rather than a texture's or a built-in material's

#ifdef __cplusplus
}
#endif

#endif // _MATERIAL_H_
