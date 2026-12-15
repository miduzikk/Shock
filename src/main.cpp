#include <SDL2/SDL.h>
#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"
#include "ui.h"
#include "drive.h"
#include "parser.h"
#include "vm.h"
#include "spu_parser.h"
#include <iostream>

int main(int argc, char* argv[]) {
    // Optional: synthetic SPU decoder test
    if (argc > 1 && std::string(argv[1]) == "--test-spu") {
        std::printf("[TEST-SPU] building synthetic SPU...\n");
        // Synthetic test with multiple lines per field.
        // 16x8 subpicture:
        //   top field (lines 0,2,4,6) = background (code 0) via "until end of line"
        //   bottom field (lines 1,3,5,7) = pattern (code 1) via "until end of line"
        // Each "until end of line" code = 16 bits (0000 0000 0000 00cc)
        // 4 lines per field * 2 bytes = 8 bytes per field.
        uint8_t top[8], bottom[8];
        for (int i = 0; i < 4; i++) {
            top[i*2+0] = 0x00; top[i*2+1] = 0x00;      // code 0
            bottom[i*2+0] = 0x00; bottom[i*2+1] = 0x01; // code 1
        }

        uint8_t pixels[16*8];
        std::memset(pixels, 0xFF, sizeof(pixels));

        decode_rle_field(top,    8, 16, 8, 0, pixels);
        decode_rle_field(bottom, 8, 16, 8, 1, pixels);

        std::printf("decoded pixels:\n");
        for (int y = 0; y < 8; y++) {
            for (int x = 0; x < 16; x++) {
                std::printf("%d ", pixels[y*16 + x]);
            }
            std::printf("\n");
        }
        return 0;
    }
    (void)argc; (void)argv;

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER | SDL_INIT_GAMECONTROLLER) != 0) {
        std::cerr << "SDL Init Error: " << SDL_GetError() << std::endl;
        return -1;
    }

    SDL_Window* window = SDL_CreateWindow(
        "Shock v1.1.1",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        800, 600, SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE
    );

    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer) {
        std::cerr << "Renderer Error: " << SDL_GetError() << std::endl;
        return -1;
    }

    // init ImGui
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();

    // init backends
    ImGui_ImplSDL2_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer2_Init(renderer);

    UI_Context ui_ctx;
    ui_init(ui_ctx);
    ui_ctx.sdl_renderer = renderer;

    // create & connect DVD drive
    DVD_Drive dvd_drive;
    dvd_drive.connect_informer(ui_ctx.informer_logs);

    DVD_Parser dvd_parser(dvd_drive);
    dvd_parser.connect_informer(ui_ctx.informer_logs);

    DVD_VM dvd_vm;
    std::filesystem::create_directories("saves");
    dvd_vm.load_sprm_config("saves/playerconfig.cfg");

    int applied_w = 0, applied_h = 0;
    bool running = true;
    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL2_ProcessEvent(&event);
            if (event.type == SDL_QUIT) running = false;
            if (event.type == SDL_KEYDOWN &&
                event.key.keysym.sym == SDLK_F11 &&
                event.key.repeat == 0) {
                Uint32 flags = SDL_GetWindowFlags(window);
                bool fs = (flags & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
                SDL_SetWindowFullscreen(window,
                    fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                ui_ctx.window_fullscreen = !fs;
            }
        }

        // update window header
        if (!ui_ctx.disc_name.empty()) {
            std::string title = "Shock v1.1.1 - " + ui_ctx.disc_name;
            SDL_SetWindowTitle(window, title.c_str());

            // Resize the window to the disc's video resolution only once, when the
            // target changes. Never do it while the window is maximized/fullscreen,
            // otherwise on Windows the window gets kicked out of its maximized
            // state and ends up parked in the top-left corner.
            if (ui_ctx.target_width != applied_w || ui_ctx.target_height != applied_h) {
                Uint32 wflags = SDL_GetWindowFlags(window);
                bool maximized = (wflags & SDL_WINDOW_MAXIMIZED) != 0;
                bool fullscreen = (wflags & SDL_WINDOW_FULLSCREEN) != 0;
                if (!maximized && !fullscreen) {
                    SDL_SetWindowSize(window, ui_ctx.target_width, ui_ctx.target_height);
                }
                applied_w = ui_ctx.target_width;
                applied_h = ui_ctx.target_height;
            }
        } else {
            SDL_SetWindowTitle(window, "Shock v1.1.1");
        }


        if (ui_ctx.should_close) {
            running = false;
        }

        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();

        // render interface
        ui_render(ui_ctx, dvd_drive, dvd_parser, dvd_vm);
        ImGui::Render();

        SDL_SetRenderDrawColor(renderer, 25, 25, 25, 255);
        SDL_RenderClear(renderer);

        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), renderer);

        SDL_RenderPresent(renderer);
    }

    dvd_drive.eject(); // unmount a mounted ISO, if any

    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
