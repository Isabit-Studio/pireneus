#include "assets/image_file.h"

#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>
#include <stdio.h>

uint8_t* image_load(const char* path, int* out_width, int* out_height)
{
    SDL_Surface* loaded = IMG_Load(path);
    SDL_Surface* rgba = loaded ? SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32) : NULL;
    SDL_DestroySurface(loaded);

    if (!rgba)
    {
        return NULL;
    }

    // The surface's rows may be padded.
    size_t row = (size_t)rgba->w * 4;
    uint8_t* pixels = SDL_malloc(row * (size_t)rgba->h);

    for (int y = 0; y < rgba->h; y++)
    {
        SDL_memcpy(pixels + (size_t)y * row, (const uint8_t*)rgba->pixels + (size_t)y * (size_t)rgba->pitch, row);
    }

    *out_width = rgba->w;
    *out_height = rgba->h;
    SDL_DestroySurface(rgba);

    return pixels;
}

Texture* image_create_texture(const char* path, int* out_width, int* out_height)
{
    char absolute[1024];
    const char* base_path = SDL_GetBasePath();
    SDL_snprintf(absolute, sizeof(absolute), "%s%s", base_path ? base_path : "", path);
    uint8_t* pixels = image_load(absolute, out_width, out_height);

    if (!pixels)
    {
        printf("Could not load the image '%s': %s\n", absolute, SDL_GetError());
        return NULL;
    }

    Texture* texture = create_texture_from_pixels(pixels, *out_width, *out_height);
    SDL_free(pixels);

    return texture;
}
