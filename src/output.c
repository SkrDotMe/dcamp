#include "output.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "miniaudio_config.h"

bool output_connect(ma_context *ctx, bool null)
{
    static const ma_backend real[] = {ma_backend_pulseaudio, ma_backend_alsa, ma_backend_jack};
    static const ma_backend silent[] = {ma_backend_null};
    ma_context_config cfg = ma_context_config_init();
    /* As mixers show it; it is copied. */
    char name[MAX_PLAYER_NAME + 20];
    snprintf(name, sizeof name, *player_name() ? APP_NAME " (%s)" : APP_NAME "%s", player_name());
    cfg.pulse.pApplicationName = name;
    cfg.jack.pClientName = name;
    return ma_context_init(null ? silent : real, null ? 1 : LEN(real), &cfg, ctx) == MA_SUCCESS;
}

static ma_bool32 add_output(ma_context *ctx, ma_device_type type, const ma_device_info *info, void *data)
{
    output_list *l = data;
    if (type != ma_device_type_playback) return MA_TRUE;
    l->v = xrealloc(l->v, (size_t)(l->n + 1) * sizeof *l->v);
    output_info *o = &l->v[l->n++];
    *o = (output_info){.is_default = info->isDefault};
    const char *id = ctx->backend == ma_backend_pulseaudio ? info->id.pulse
                     : ctx->backend == ma_backend_alsa ? info->id.alsa : "";
    snprintf(o->id, sizeof o->id, "%s", id);
    snprintf(o->name, sizeof o->name, "%s", *info->name ? info->name : id);
    return MA_TRUE;
}

bool output_read(output_list *l, bool null)
{
    *l = (output_list){0};
    /* Always a new connection: an old one may belong to a server that is gone. */
    ma_context *ctx = xcalloc(1, sizeof *ctx);
    bool ok = output_connect(ctx, null);
    if (ok) {
        l->backend = ma_get_backend_name(ctx->backend);
        l->kind = (int)ctx->backend;
        ok = ma_context_enumerate_devices(ctx, add_output, l) == MA_SUCCESS;
        ma_context_uninit(ctx);
    }
    free(ctx);
    return ok;
}

void output_list_free(output_list *l)
{
    free(l->v);
    *l = (output_list){0};
}

int output_find(const output_list *l, const char *text)
{
    strlist names = {0};
    for (int i = 0; i < l->n; i++) {
        if (*text && !strcmp(l->v[i].id, text)) {
            strlist_free(&names);
            return i;
        }
        strlist_push(&names, xstrdup(l->v[i].name));
    }
    int found = find_name(&names, text);
    strlist_free(&names);
    return found;
}

int output_again(const output_list *l, const char *name, const char *id)
{
    int same_name = -1;
    for (int i = l->n - 1; i >= 0; i--) {
        if (*id && !strcmp(l->v[i].id, id)) return i;
        if (!strcmp(l->v[i].name, name)) same_name = i;
    }
    return same_name;
}
