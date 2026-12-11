#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#ifdef LoadImage
#undef LoadImage
#endif
#include "core/image_io.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--check-pixel") {
        const auto image = gfx::LoadImage(std::filesystem::u8path(argv[2]));
        const auto offset = (size_t(image.height / 2) * image.width + image.width / 2) * 4;
        const auto* pixel = image.rgba.data() + offset;
        std::printf("Center pixel is %u %u %u\n", pixel[0], pixel[1], pixel[2]);
        return pixel[1] >= 180 && pixel[0] <= 60 && pixel[2] <= 100 ? 0 : 3;
    }
    if (argc != 2 || !SDL_Init(SDL_INIT_VIDEO)) return 1;
    const auto control = std::filesystem::u8path(argv[1]);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    auto* window = SDL_CreateWindow("Desktop capture test", 128, 128, SDL_WINDOW_OPENGL);
    auto context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!context) {
        std::fprintf(stderr, "%s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_SetSwapInterval(0);
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    const unsigned char texel[] = {12, 224, 48, 255};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEnable(GL_TEXTURE_2D);
    glViewport(0, 0, 128, 128);
    const GLfloat vertices[] = {-1, -1, 1, -1, 0, 1};
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, vertices);
    std::ofstream ticks(control / "ticks");
    for (unsigned frames = 0; !std::filesystem::exists(control / "exit"); ++frames) {
        SDL_Event event;
        while (SDL_PollEvent(&event))
            if (event.type == SDL_EVENT_QUIT) return 0;
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (!SDL_GL_SwapWindow(window)) return 2;
        if (frames % 4 == 0) ticks << '.' << std::flush;
        SDL_Delay(14);
    }
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
}
