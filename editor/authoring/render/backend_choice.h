#ifndef _BACKEND_CHOICE_H_
#define _BACKEND_CHOICE_H_

#ifdef __cplusplus
extern "C" {
#endif

// Asks which rendering backend to use, on Windows, the one platform with a choice to make. Call it before
// create_renderer(). Nothing is asked when PIRENEUS_RENDERER says it already ; games have their project's setting.
void renderer_ask_backend(void);

#ifdef __cplusplus
}
#endif

#endif // _BACKEND_CHOICE_H_
