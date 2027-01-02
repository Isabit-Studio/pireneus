#include "project/project_settings.h"

#include <SDL3/SDL.h>

void project_apply_quality_preset(ProjectSettings* settings, QualityPreset preset)
{
    Render3DQuality* q = &settings->quality;
    settings->quality_preset = preset;

    switch (preset)
    {
    case QUALITY_LOW:
        q->render_scale = 0.75f;
        q->shadow_resolution = 1024;
        q->shadow_cascades = 2;
        q->shadow_samples = 8;
        q->shadow_distance = 60.0f;
        q->local_shadow_atlas = 2048;
        q->local_shadow_lights = 4;
        q->ao_enabled = 0;
        q->ao_slices = 2;
        q->ao_steps = 3;
        q->bloom_enabled = 0;
        q->fxaa_enabled = 1;
        q->msaa_samples = 1;
        break;

    case QUALITY_MEDIUM:
        q->render_scale = 1.0f;
        q->shadow_resolution = 1024;
        q->shadow_cascades = 3;
        q->shadow_samples = 12;
        q->shadow_distance = 90.0f;
        q->local_shadow_atlas = 4096;
        q->local_shadow_lights = 8;
        q->ao_enabled = 1;
        q->ao_slices = 2;
        q->ao_steps = 3;
        q->bloom_enabled = 1;
        q->fxaa_enabled = 1;
        q->msaa_samples = 2;
        break;

    case QUALITY_HIGH:
        q->render_scale = 1.0f;
        q->shadow_resolution = 2048;
        q->shadow_cascades = 3;
        q->shadow_samples = 24;
        q->shadow_distance = 120.0f;
        q->local_shadow_atlas = 4096;
        q->local_shadow_lights = 12;
        q->ao_enabled = 1;
        q->ao_slices = 3;
        q->ao_steps = 5;
        q->bloom_enabled = 1;
        q->fxaa_enabled = 1;
        q->msaa_samples = 4;
        break;

    case QUALITY_ULTRA:
        q->render_scale = 1.5f;
        q->shadow_resolution = 4096;
        q->shadow_cascades = 4;
        q->shadow_samples = 32;
        q->shadow_distance = 200.0f;
        q->local_shadow_atlas = 8192;
        q->local_shadow_lights = 24;
        q->ao_enabled = 1;
        q->ao_slices = 4;
        q->ao_steps = 8;
        q->bloom_enabled = 1;
        q->fxaa_enabled = 1;
        q->msaa_samples = 8;
        break;

    default:
        break;
    }

    if (preset == QUALITY_CUSTOM)
    {
        return;
    }

    // Each pipeline's own anti-aliasing : MSAA for Forward+, TAA (sharpened) and reflections for Deferred+.
    int deferred = settings->render_path == RENDER_PATH_DEFERRED_PLUS;
    q->taa_enabled = deferred && preset != QUALITY_LOW;
    q->sharpness = q->taa_enabled ? 0.4f : 0.0f;
    q->fxaa_enabled = !q->taa_enabled && (deferred || q->msaa_samples <= 1);
    q->ssr_enabled = deferred && preset != QUALITY_LOW;
    q->ssr_steps = preset == QUALITY_ULTRA ? 48 : preset == QUALITY_HIGH ? 32 : 20;
    q->volumetrics_enabled = preset != QUALITY_LOW;
    q->volumetric_steps = preset == QUALITY_ULTRA ? 48 : preset == QUALITY_HIGH ? 24 : 16;
    q->volumetric_local_lights = preset == QUALITY_HIGH || preset == QUALITY_ULTRA;
    settings->streaming.texture_detail = preset == QUALITY_LOW ? -1.0f : preset == QUALITY_MEDIUM ? -0.5f : 0.0f;
    settings->streaming.mesh_error = preset == QUALITY_LOW ? 2.0f : preset == QUALITY_MEDIUM ? 1.5f : preset == QUALITY_HIGH ? 1.0f : 0.5f;
    q->lightmap_bicubic = 1; // three more texture reads : nothing next to what it does for the shadows

    // Realtime GI : Deferred+'s, from High up (where the GPU traces rays) ; Forward+ relies on the bake.
    q->gi_enabled = deferred && (preset == QUALITY_HIGH || preset == QUALITY_ULTRA);
    q->gi_rays = preset == QUALITY_ULTRA ? 128 : 64;
    q->gi_spacing = preset == QUALITY_ULTRA ? 1.0f : 1.5f;
    q->gi_lights = preset == QUALITY_ULTRA ? 32 : 16;
}
