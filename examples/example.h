#ifndef _EXAMPLE_H_
#define _EXAMPLE_H_

// One example of the single examples executable (see launcher/main.cpp). The launcher owns the window,
// the renderer and Dear ImGui ; an example only provides what's specific to it, split around the frame :
//
//     pireneus_imgui_new_frame();
//     example->update();            // input, ImGui panels, self-contained offscreen passes
//     pireneus_imgui_prepare_frame();
//     begin_frame();
//     example->render();            // drawing into the window
//     pireneus_imgui_draw();
//     end_frame();
//
// Every example gets its own Dear ImGui context, so docked layouts don't leak from one to the other.

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
    const char* id;          // what the --example command line option takes
    const char* title;
    const char* description;
    int (*init)(void);       // optional ; 0 on failure
    void (*update)(void);    // optional
    void (*render)(void);    // optional
    void (*shutdown)(void);  // optional ; the GPU is idle when it's called
} Example;

extern const Example example_hello_triangle;
extern const Example example_2d_test;
extern const Example example_pixel_perfect;
extern const Example example_forward_plus;
extern const Example example_deferred_plus;
extern const Example example_skinned_animation;

#ifdef __cplusplus
}
#endif

#endif // _EXAMPLE_H_
