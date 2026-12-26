#include "file_picker_internal.h"

#include <stdatomic.h>
#include <stdlib.h>

struct MdFilePick {
    atomic_uint refs;
    atomic_bool done;
    MdFileResult result;
    char *path;
};

void md_file_pick_destroy(MdFilePick *pick) {
    if (pick && atomic_fetch_sub(&pick->refs, 1) == 1) {
        free(pick->path);
        free(pick);
    }
}

static MdFilePick *pick_async(MdFilePickMode mode, void *parent, const char *title,
                              const char *name) {
    MdFilePick *pick = calloc(1, sizeof(*pick));
    if (!pick) return NULL;
    atomic_init(&pick->refs, 2);
    atomic_init(&pick->done, false);
    md_file_picker_start(pick, mode, parent, title, name);
    return pick;
}

MdFilePick *md_file_pick_save_async(void *parent, const char *title, const char *name) {
    return pick_async(MD_FILE_PICK_SAVE, parent, title, name);
}

MdFilePick *md_file_pick_open_async(void *parent, const char *title) {
    return pick_async(MD_FILE_PICK_OPEN, parent, title, NULL);
}

void md_file_picker_complete(MdFilePick *pick, MdFileResult result, char *path) {
    pick->result = result;
    pick->path = path;
    atomic_store(&pick->done, true);
    md_file_pick_destroy(pick);
}

bool md_file_pick_poll(MdFilePick *pick, MdFileResult *result, char **path) {
    if (!atomic_load(&pick->done)) return false;
    *result = pick->result;
    *path = pick->path;
    pick->path = NULL;
    return true;
}

#if !defined(__APPLE__) && !defined(MD_FILE_ACTIONS_TEST)
#include <SDL2/SDL.h>

typedef struct {
    MdFilePick *pick;
    MdFilePickMode mode;
    void *parent;
    char *title, *name;
} PickerWorker;

static void free_worker(PickerWorker *worker) {
    if (!worker) return;
    SDL_free(worker->title);
    SDL_free(worker->name);
    free(worker);
}

static int run_picker(void *data) {
    PickerWorker *worker = data;
    char *path = NULL;
    MdFileResult result = md_file_picker_native(worker->mode, worker->parent, worker->title,
                                                worker->name, &path);
    MdFilePick *pick = worker->pick;
    free_worker(worker);
    md_file_picker_complete(pick, result, path);
    return 0;
}

void md_file_picker_start(MdFilePick *pick, MdFilePickMode mode, void *parent,
                          const char *title, const char *name) {
    PickerWorker *worker = calloc(1, sizeof(*worker));
    if (worker) {
        worker->pick = pick;
        worker->mode = mode;
        worker->parent = parent;
        worker->title = SDL_strdup(title);
        worker->name = name ? SDL_strdup(name) : NULL;
        if (worker->title && (worker->name || !name)) {
            SDL_Thread *thread = SDL_CreateThread(run_picker, "file picker", worker);
            if (thread) {
                SDL_DetachThread(thread);
                return;
            }
        }
    }
    free_worker(worker);
    md_file_picker_complete(pick, MD_FILE_UNAVAILABLE, NULL);
}
#endif
