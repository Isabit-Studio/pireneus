#include "render/backend_choice.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "renderer/renderer.h"

#if defined(_WIN32) && !defined(PIRENEUS_UWP)

// A native SDL message box rather than a terminal prompt, so it also works with no console. Enter picks the
// compiled-in default (the PIRENEUS_RENDERER CMake variable), as does closing the dialog or any failure to show it.
void renderer_ask_backend(void)
{
    enum { CHOICE_VULKAN = 1, CHOICE_DX12 = 2 };

    if (SDL_getenv("PIRENEUS_RENDERER"))
    {
        return;
    }

    int default_is_dx12 = SDL_strcmp(renderer_default_backend(), "dx12") == 0;
    SDL_MessageBoxButtonFlags default_flags = SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;

    SDL_MessageBoxButtonData buttons[2];
    buttons[0].flags = default_is_dx12 ? 0 : default_flags;
    buttons[0].buttonID = CHOICE_VULKAN;
    buttons[0].text = default_is_dx12 ? "Vulkan" : "Vulkan (default)";
    buttons[1].flags = default_is_dx12 ? default_flags : 0;
    buttons[1].buttonID = CHOICE_DX12;
    buttons[1].text = default_is_dx12 ? "DirectX 12 (default)" : "DirectX 12";

    SDL_MessageBoxData data;
    SDL_zero(data);
    data.flags = SDL_MESSAGEBOX_INFORMATION | SDL_MESSAGEBOX_BUTTONS_LEFT_TO_RIGHT;
    data.window = NULL;
    data.title = "Pireneus";
    data.message = "Select a rendering backend:";
    data.numbuttons = 2;
    data.buttons = buttons;

    int choice = -1;

    if (!SDL_ShowMessageBox(&data, &choice))
    {
        printf("Unable to show the backend selection dialog (%s), using the default backend.\n", SDL_GetError());
    }

    renderer_set_backend(choice == CHOICE_VULKAN ? "vulkan" : choice == CHOICE_DX12 ? "dx12" : renderer_default_backend());
}

#else

void renderer_ask_backend(void)
{
}

#endif
