#include "host_features.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct {
    const char *key, *name;
    int def;   // on when the file does not say
} kFeatures[FEAT_COUNT] = {
    [FEAT_FPS] = {"fps_counter", "FPS COUNTER", 1},   // (new key, on: the old "fps" off does not carry over)
    [FEAT_NO_RESETTI] = {"no_resetti", "NEVER GET RESETTI", 0},
    [FEAT_SMOOTH] = {"smooth_edges", "SMOOTH PIXEL EDGES", 0},   // (new key, off: no smoothing)
};
static int sOn[FEAT_COUNT];
static char sPath[1024];

static void save(void) {
    if (!sPath[0]) return;
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", sPath);
    FILE *f = fopen(tmp, "w");
    if (!f) { fprintf(stderr, "features: can't write %s\n", tmp); return; }
    fprintf(f, "# Animal Crossing: Wild World (native): optional features, 1 on, 0 off (the settings screen)\n");
    for (int i = 0; i < FEAT_COUNT; i++) fprintf(f, "%s=%d\n", kFeatures[i].key, sOn[i]);
    if (fclose(f) != 0 || rename(tmp, sPath) != 0) fprintf(stderr, "features: can't write %s\n", sPath);
}

void features_init(const char *path) {
    snprintf(sPath, sizeof sPath, "%s", path ? path : "");
    for (int i = 0; i < FEAT_COUNT; i++) sOn[i] = kFeatures[i].def;
    FILE *f = sPath[0] ? fopen(sPath, "r") : NULL;
    int found[FEAT_COUNT] = {0};
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            if (line[0] == '#') continue;
            line[strcspn(line, "\r\n")] = 0;
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = 0;
            for (int i = 0; i < FEAT_COUNT; i++)
                if (!strcmp(line, kFeatures[i].key)) sOn[i] = atoi(eq + 1) != 0, found[i] = 1;
        }
        fclose(f);
    }
    int missing = 0;   // a key the file does not have yet: written out with its default, so it can be edited there
    for (int i = 0; i < FEAT_COUNT; i++) missing |= !found[i];
    if (missing) save();
    for (int i = 0; i < FEAT_COUNT; i++) fprintf(stderr, "features: %s %s\n", kFeatures[i].key, sOn[i] ? "on" : "off");
}

int feature_on(int f) { return f == FEAT_CIRCLE_PAD || (f >= 0 && f < FEAT_COUNT && sOn[f]); }

static int env_off(const char *name) { return getenv(name) && atoi(getenv(name)) == 0; }
int host_local_play_on(void) { return !env_off("ACWW_LOCAL_PLAY"); }
int host_never_resetti(void) { return feature_on(FEAT_NO_RESETTI) || getenv("ACWW_NO_RESETTI"); }   // (env: headless test runs)
int host_wiimmfi_on(void) { return !env_off("ACWW_WIIMMFI"); }

void feature_set(int f, int on) {
    if (f < 0 || f >= FEAT_COUNT || sOn[f] == (on != 0)) return;
    sOn[f] = on != 0;
    fprintf(stderr, "features: %s %s\n", kFeatures[f].key, sOn[f] ? "on" : "off");
    save();
}

const char *feature_name(int f) { return f >= 0 && f < FEAT_COUNT ? kFeatures[f].name : ""; }
