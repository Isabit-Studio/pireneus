// Tone mapping, shared by the final pass (render3d.slang) and the debug views, which show light the same way.

#ifndef TONEMAP_SLANG
#define TONEMAP_SLANG

// Stephen Hill's fit of the ACES reference rendering transform.
float3 aces_fitted(float3 c)
{
    float3 v = float3(0.59719 * c.r + 0.35458 * c.g + 0.04823 * c.b,
                      0.07600 * c.r + 0.90834 * c.g + 0.01566 * c.b,
                      0.02840 * c.r + 0.13383 * c.g + 0.83777 * c.b);
    float3 a = v * (v + 0.0245786) - 0.000090537;
    float3 b = v * (0.983729 * v + 0.4329510) + 0.238081;
    float3 r = a / b;
    return float3(1.60475 * r.r - 0.53108 * r.g - 0.07367 * r.b,
                  -0.10256 * r.r + 1.10813 * r.g - 0.00605 * r.b,
                  -0.00327 * r.r - 0.07276 * r.g + 1.07602 * r.b);
}

// Khronos PBR Neutral : keeps base colors faithful.
float3 khronos_neutral(float3 color)
{
    float x = min(color.r, min(color.g, color.b));
    float offset = x < 0.08 ? x - 6.25 * x * x : 0.04;
    color -= offset;

    float peak = max(color.r, max(color.g, color.b));

    if (peak < 0.76)
    {
        return color;
    }

    float d = 1.0 - 0.76;
    float new_peak = 1.0 - d * d / (peak + d - 0.76);
    color *= new_peak / peak;

    float g = 1.0 - 1.0 / (0.15 * (peak - new_peak) + 1.0);
    return lerp(color, float3(new_peak, new_peak, new_peak), g);
}

float3 linear_to_srgb(float3 c)
{
    float3 low = c * 12.92;
    float3 high = 1.055 * pow(max(c, float3(1e-6, 1e-6, 1e-6)), float3(1.0 / 2.4, 1.0 / 2.4, 1.0 / 2.4)) - 0.055;
    return float3(c.r <= 0.0031308 ? low.r : high.r, c.g <= 0.0031308 ? low.g : high.g, c.b <= 0.0031308 ? low.b : high.b);
}

// `tonemapper` : a Render3DTonemapper. Linear in, linear out.
float3 tone_map(float3 color, int tonemapper)
{
    if (tonemapper == 0)
    {
        color = aces_fitted(color);
    }
    else if (tonemapper == 1)
    {
        color = khronos_neutral(color);
    }
    else if (tonemapper == 2)
    {
        color = color / (1.0 + color);
    }

    return saturate(color);
}

#endif // TONEMAP_SLANG
