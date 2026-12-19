/* divan — a couch UI for Lutris runners + RetroArch + internet radio.
 *
 * Single C file, SDL2 + sqlite3 + stb_image. Designed for an
 * Xbox controller on a TV: full-screen coverart grid, category rail,
 * on-screen search keyboard, launch-and-return. Coverart is decoded
 * once, downscaled to tile size, and kept in a capped LRU texture
 * cache. An animated night-sky starfield (stars=0 in config to
 * disable) redraws at ~20fps; without it idle CPU is ~zero.
 *
 * Keys / pad:  D-pad + left stick move, A/Enter launch, B/Esc back,
 * LB/RB (or Tab) switch category, X favorite, Y search, Start quit.
 * Keyboard arrows + Enter/Esc mirror the pad.
 *
 * Radio: one rail entry; genres live in a sidebar inside the Radio
 * section (Left from the first column focuses it, Up/Down picks a
 * genre, Right/A returns to the grid). Import an .m3u playlist
 * (setup screen, radio_playlist= in
 * config, or --radio FILE; otherwise ~/.config/divan/radio.m3u,
 * ~/gaming-radio.m3u, ~/Music/gaming-radio.m3u, ~/radio.m3u are
 * tried). Stations appear under the Radio rail entry with
 * generated tile graphics (or a tvg-logo image when the playlist
 * names one: local files load directly, http(s) logos are fetched
 * with curl into ~/.cache/divan/logos/ in the background and swap in
 * when they land; radio_logos=0 in config disables fetching).
 * Playback is mpv (mpv_bin= in config): A/Enter plays or
 * pauses the focused station, B/Esc stops playback before going
 * back, LT/RT (or +/-) volume, Space pause/resume. Radio keeps
 * playing into games; stop it with B first for game audio only.
 */
#define _POSIX_C_SOURCE 200809L
#include <SDL.h>
#include <sqlite3.h>
#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "../vendor/stb_truetype.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#include "../vendor/stb_image.h"

/* ------------------------------------------------------------------ */
/* small helpers                                                       */

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    memcpy(p, s, n);
    return p;
}
static char *xstrndup(const char *s, size_t n) {
    char *p = malloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}
static int ci_contains(const char *hay, const char *needle) {
    if (!*needle) return 1;
    size_t hn = strlen(hay), nn = strlen(needle);
    if (nn > hn) return 0;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t j = 0;
        while (j < nn && tolower((unsigned char)hay[i + j]) ==
                             tolower((unsigned char)needle[j]))
            j++;
        if (j == nn) return 1;
    }
    return 0;
}
static char *path_join(const char *a, const char *b) {
    size_t n = strlen(a) + strlen(b) + 2;
    char *p = malloc(n);
    snprintf(p, n, "%s/%s", a, b);
    return p;
}
static int file_exists(const char *p) {
    struct stat st;
    return p && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}
static const char *home_dir(void) {
    const char *h = getenv("HOME");
    return h ? h : "/tmp";
}

/* ------------------------------------------------------------------ */
/* config                                                              */

typedef struct {
    char *lutris_data;    /* ~/.local/share/lutris */
    char *lutris_config;  /* ~/.config/lutris */
    char *retroarch_dir;  /* ~/.config/retroarch */
    char *retroarch_bin;  /* retroarch */
    char *lutris_bin;     /* lutris */
    char *font_path;      /* NULL = search */
    char *radio_playlist; /* .m3u path, NULL = auto-discover */
    char *mpv_bin;        /* mpv */
    int radio_logos;      /* fetch tvg-logo URLs with curl */
    int stars;            /* animated night-sky background */
    int sky_realtime;     /* sky colour follows local time of day */
    int weather;          /* sky conditions follow live weather */
    int cards;            /* encyclopedia data cards (Wikipedia) */
    char *weather_lat;    /* optional; else IP geolocation */
    char *weather_lon;
    int fullscreen;
    int tile_w;           /* cover tile width px at 1080p scale */
} Config;

static void config_defaults(Config *c) {
    const char *xdg_data = getenv("XDG_DATA_HOME");
    const char *xdg_cfg = getenv("XDG_CONFIG_HOME");
    char buf[1024];
    if (xdg_data && *xdg_data) snprintf(buf, sizeof buf, "%s/lutris", xdg_data);
    else snprintf(buf, sizeof buf, "%s/.local/share/lutris", home_dir());
    c->lutris_data = xstrdup(buf);
    if (xdg_cfg && *xdg_cfg) snprintf(buf, sizeof buf, "%s/lutris", xdg_cfg);
    else snprintf(buf, sizeof buf, "%s/.config/lutris", home_dir());
    c->lutris_config = xstrdup(buf);
    if (xdg_cfg && *xdg_cfg) snprintf(buf, sizeof buf, "%s/retroarch", xdg_cfg);
    else snprintf(buf, sizeof buf, "%s/.config/retroarch", home_dir());
    c->retroarch_dir = xstrdup(buf);
    c->retroarch_bin = xstrdup("retroarch");
    c->lutris_bin = xstrdup("lutris");
    c->font_path = NULL;
    c->radio_playlist = NULL;
    c->mpv_bin = xstrdup("mpv");
    c->radio_logos = 1;
    c->stars = 1;
    c->sky_realtime = 1;
    c->weather = 1;
    c->cards = 1;
    c->weather_lat = NULL;
    c->weather_lon = NULL;
    c->fullscreen = 1;
    c->tile_w = 220;
}

static void config_load(Config *c) {
    char path[1024];
    snprintf(path, sizeof path, "%s/.config/divan/config.ini", home_dir());
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#' || line[0] == ';') continue;
        *eq = 0;
        char *key = line, *val = eq + 1;
        while (*key && isspace((unsigned char)*key)) key++;
        char *end = key + strlen(key);
        while (end > key && isspace((unsigned char)end[-1])) *--end = 0;
        while (*val && isspace((unsigned char)*val)) val++;
        end = val + strlen(val);
        while (end > val && isspace((unsigned char)end[-1])) *--end = 0;
        struct { const char *k; char **dst; } strs[] = {
            {"lutris_data", &c->lutris_data},
            {"lutris_config", &c->lutris_config},
            {"retroarch_dir", &c->retroarch_dir},
            {"retroarch_bin", &c->retroarch_bin},
            {"lutris_bin", &c->lutris_bin},
            {"font", &c->font_path},
            {"radio_playlist", &c->radio_playlist},
            {"mpv_bin", &c->mpv_bin},
        };
        for (size_t i = 0; i < sizeof strs / sizeof *strs; i++)
            if (!strcmp(key, strs[i].k)) {
                free(*strs[i].dst);
                *strs[i].dst = xstrdup(val);
            }
        if (c->radio_playlist && !*c->radio_playlist) {
            free(c->radio_playlist);
            c->radio_playlist = NULL;
        }
        if (!strcmp(key, "radio_logos")) c->radio_logos = atoi(val);
        else if (!strcmp(key, "stars")) c->stars = atoi(val);
        else if (!strcmp(key, "sky_realtime")) c->sky_realtime = atoi(val);
        else if (!strcmp(key, "weather")) c->weather = atoi(val);
        else if (!strcmp(key, "cards")) c->cards = atoi(val);
        else if (!strcmp(key, "weather_lat")) {
            free(c->weather_lat);
            c->weather_lat = xstrdup(val);
        } else if (!strcmp(key, "weather_lon")) {
            free(c->weather_lon);
            c->weather_lon = xstrdup(val);
        }
        if (!strcmp(key, "fullscreen")) c->fullscreen = atoi(val);
        if (!strcmp(key, "tile_w")) c->tile_w = atoi(val);
    }
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* game model                                                          */

typedef struct Game {
    long id;              /* lutris id, -1 for retroarch history */
    char *name, *slug, *runner, *platform, *configpath, *directory;
    char *categories;     /* comma-separated lutris categories */
    int year, favorite, installed;
    double playtime_h;
    long lastplayed;
    int is_retroarch;
    char *ra_core, *ra_content;
    int is_radio;
    char *radio_url, *radio_group, *radio_logo_url;
    char *art_path;       /* resolved coverart file or NULL */
    char *card_extract;   /* encyclopedia summary or NULL */
    char *card_genre;     /* comma-separated genres or NULL */
    char *card_developer;
    int card_year;
    int card_state;       /* 0 unknown, 1 fetching, 2 loaded/none */
    SDL_Texture *tex;     /* cover texture (LRU cached) */
    SDL_Texture *label;   /* name label texture */
    int label_w;
    long tex_used;        /* LRU tick */
} Game;

static Game *games = NULL;
static int ngames = 0, games_cap = 0;

static Game *game_new(void) {
    if (ngames == games_cap) {
        games_cap = games_cap ? games_cap * 2 : 128;
        games = realloc(games, games_cap * sizeof *games);
    }
    Game *g = &games[ngames++];
    memset(g, 0, sizeof *g);
    g->id = -1;
    g->installed = 1;
    return g;
}

/* categories shown in the rail */
static char **rail = NULL;
static int nrail = 0;
static void rail_add(const char *name) {
    for (int i = 0; i < nrail; i++)
        if (!strcmp(rail[i], name)) return;
    rail = realloc(rail, (nrail + 1) * sizeof *rail);
    rail[nrail++] = xstrdup(name);
}

/* ------------------------------------------------------------------ */
/* lutris data                                                         */

static char *find_art(const Config *c, const char *slug) {
    if (!slug || !*slug) return NULL;
    static const char *dirs[] = {"coverart", "banners", "icons"};
    static const char *exts[] = {".jpg", ".png", ".jpeg", ".webp"};
    for (size_t d = 0; d < 3; d++)
        for (size_t e = 0; e < 4; e++) {
            char rel[512];
            snprintf(rel, sizeof rel, "%s/%s%s", dirs[d], slug, exts[e]);
            char *p = path_join(c->lutris_data, rel);
            if (file_exists(p)) return p;
            free(p);
        }
    return NULL;
}

/* Favorites live in pga.db when the schema has the column. Older
 * Lutris schemas don't, and RetroArch-history games never do, so
 * those favorites persist in ~/.config/divan/favorites.txt instead
 * (one key per line: "lutris:<slug>" / "retroarch:<content path>" /
 * "radio:<stream url>"). */
static char **local_favs = NULL;
static int nlocal_favs = 0, local_favs_cap = 0, local_favs_loaded = 0;
static int lutris_has_favorite_col = 0;

static char *fav_key(const Game *g) {
    const char *kind = g->is_radio ? "radio"
                       : g->is_retroarch ? "retroarch" : "lutris";
    const char *ident = g->is_radio
                            ? (g->radio_url ? g->radio_url : "")
                            : g->is_retroarch
                            ? (g->ra_content ? g->ra_content : "")
                            : (g->slug && *g->slug ? g->slug
                                                   : (g->name ? g->name : ""));
    size_t n = strlen(kind) + strlen(ident) + 2;
    char *key = malloc(n);
    snprintf(key, n, "%s:%s", kind, ident);
    return key;
}
static void load_local_favorites(void) {
    if (local_favs_loaded) return;
    local_favs_loaded = 1;
    char path[1024];
    snprintf(path, sizeof path, "%s/.config/divan/favorites.txt", home_dir());
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n || line[0] == '#') continue;
        if (nlocal_favs == local_favs_cap) {
            local_favs_cap = local_favs_cap ? local_favs_cap * 2 : 32;
            local_favs = realloc(local_favs, local_favs_cap * sizeof *local_favs);
        }
        local_favs[nlocal_favs++] = xstrdup(line);
    }
    fclose(f);
}
static int local_fav_contains(const Game *g) {
    load_local_favorites();
    char *key = fav_key(g);
    int found = 0;
    for (int i = 0; i < nlocal_favs; i++)
        if (!strcmp(local_favs[i], key)) found = 1;
    free(key);
    return found;
}
static void local_fav_store(const Game *g) {
    load_local_favorites();
    char *key = fav_key(g);
    int at = -1;
    for (int i = 0; i < nlocal_favs; i++)
        if (!strcmp(local_favs[i], key)) at = i;
    if (g->favorite && at < 0) {
        if (nlocal_favs == local_favs_cap) {
            local_favs_cap = local_favs_cap ? local_favs_cap * 2 : 32;
            local_favs = realloc(local_favs, local_favs_cap * sizeof *local_favs);
        }
        local_favs[nlocal_favs++] = key;
    } else if (!g->favorite && at >= 0) {
        free(local_favs[at]);
        local_favs[at] = local_favs[--nlocal_favs];
        free(key);
    } else {
        free(key);
    }
    char dir[1024], path[1100], cmd[1100];
    snprintf(dir, sizeof dir, "%s/.config/divan", home_dir());
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir);
    if (system(cmd) != 0) {}
    snprintf(path, sizeof path, "%s/favorites.txt", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < nlocal_favs; i++) fprintf(f, "%s\n", local_favs[i]);
    fclose(f);
}

static int load_lutris(const Config *c) {
    char *dbpath = path_join(c->lutris_data, "pga.db");
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(dbpath, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        fprintf(stderr, "divan: cannot open %s\n", dbpath);
        free(dbpath);
        return 0;
    }
    free(dbpath);
    /* schema varies across Lutris versions (favorite/playtime/... may
     * be absent): introspect and select NULL for missing columns */
    char cols[2048] = "";
    {
        sqlite3_stmt *pragma = NULL;
        char present[128][64];
        int npresent = 0;
        if (sqlite3_prepare_v2(db, "PRAGMA table_info(games)", -1, &pragma,
                               NULL) == SQLITE_OK) {
            while (sqlite3_step(pragma) == SQLITE_ROW && npresent < 128) {
                const unsigned char *cn = sqlite3_column_text(pragma, 1);
                if (cn) snprintf(present[npresent++], 64, "%s", cn);
            }
            sqlite3_finalize(pragma);
        }
        static const char *wanted[] = {
            "id", "name", "slug", "runner", "platform", "year", "favorite",
            "installed", "playtime", "lastplayed", "configpath", "directory",
        };
        for (size_t i = 0; i < sizeof wanted / sizeof *wanted; i++) {
            int found = 0;
            for (int j = 0; j < npresent; j++)
                if (!strcmp(present[j], wanted[i])) found = 1;
            if (!strcmp(wanted[i], "favorite"))
                lutris_has_favorite_col = found;
            char piece[96];
            snprintf(piece, sizeof piece, "%s%s", i ? ", " : "",
                     found ? wanted[i] : "NULL");
            strncat(cols, piece, sizeof cols - strlen(cols) - 1);
        }
    }
    char sql[4096];
    snprintf(sql, sizeof sql,
             "SELECT %s,"
             " (SELECT group_concat(cat.name, ',') FROM categories cat"
             "   JOIN games_categories gc ON gc.category_id = cat.id"
             "   WHERE gc.game_id = games.id)"
             " FROM games ORDER BY name COLLATE NOCASE", cols);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        /* no categories tables: retry without the join */
        snprintf(sql, sizeof sql,
                 "SELECT %s, NULL FROM games ORDER BY name COLLATE NOCASE",
                 cols);
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
            fprintf(stderr, "divan: pga.db query failed: %s\n",
                    sqlite3_errmsg(db));
            sqlite3_close(db);
            return 0;
        }
    }
    int count = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *name = sqlite3_column_text(st, 1);
        if (!name) continue;
        Game *g = game_new();
        g->id = sqlite3_column_int64(st, 0);
        g->name = xstrdup((const char *)name);
        g->slug = xstrdup((const char *)sqlite3_column_text(st, 2));
        g->runner = xstrdup((const char *)sqlite3_column_text(st, 3));
        g->platform = xstrdup((const char *)sqlite3_column_text(st, 4));
        g->year = sqlite3_column_int(st, 5);
        g->favorite = sqlite3_column_int(st, 6);
        g->installed = sqlite3_column_int(st, 7);
        g->playtime_h = sqlite3_column_double(st, 8);
        g->lastplayed = (long)sqlite3_column_int64(st, 9);
        g->configpath = xstrdup((const char *)sqlite3_column_text(st, 10));
        g->directory = xstrdup((const char *)sqlite3_column_text(st, 11));
        g->categories = xstrdup((const char *)sqlite3_column_text(st, 12));
        if (!lutris_has_favorite_col && local_fav_contains(g))
            g->favorite = 1;
        g->art_path = find_art(c, g->slug);
        count++;
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return count;
}

static void set_favorite(const Config *c, Game *g) {
    if (g->is_radio || g->id < 0 || !lutris_has_favorite_col) {
        local_fav_store(g);
        return;
    }
    char *dbpath = path_join(c->lutris_data, "pga.db");
    sqlite3 *db = NULL;
    if (sqlite3_open(dbpath, &db) == SQLITE_OK) {
        char sql[128];
        snprintf(sql, sizeof sql,
                 "UPDATE games SET favorite=%d WHERE id=%ld",
                 g->favorite, g->id);
        sqlite3_exec(db, sql, NULL, NULL, NULL);
        sqlite3_close(db);
    }
    free(dbpath);
}


/* ------------------------------------------------------------------ */
/* internet radio: .m3u import + mpv playback                          */

static int bin_found(const char *name);
static char *g_radio_playlist_path = NULL;

static char *expand_home(const char *path) {
    if (path && path[0] == '~' && path[1] == '/') {
        char buf[1200];
        snprintf(buf, sizeof buf, "%s%s", home_dir(), path + 1);
        return xstrdup(buf);
    }
    return xstrdup(path ? path : "");
}

/* value of attr="..." in an #EXTINF line, or NULL */
static char *extinf_attr(const char *line, const char *attr) {
    char pat[64];
    snprintf(pat, sizeof pat, "%s=\"", attr);
    const char *p = strstr(line, pat);
    if (!p) return NULL;
    p += strlen(pat);
    const char *end = strchr(p, '"');
    if (!end) return NULL;
    return xstrndup(p, (size_t)(end - p));
}


/* tvg-logo caching: http(s) logos are fetched with curl into
 * ~/.cache/divan/logos/<url-hash>.<ext>, at most 4 at a time, in the
 * background. A station shows its generated tile until the logo
 * lands, then swaps. Cache hits load immediately, including --dump. */
static char *logo_cache_dir(void) {
    const char *xdg = getenv("XDG_CACHE_HOME");
    char buf[1100];
    if (xdg && *xdg) snprintf(buf, sizeof buf, "%s/divan/logos", xdg);
    else snprintf(buf, sizeof buf, "%s/.cache/divan/logos", home_dir());
    return xstrdup(buf);
}
static char *logo_cache_path(const char *url) {
    unsigned long hash = 5381;
    for (const char *p = url; *p; p++) hash = hash * 33 + (unsigned char)*p;
    const char *ext = ".img";
    const char *dot = strrchr(url, '.');
    if (dot && (!strcasecmp(dot, ".png") || !strcasecmp(dot, ".jpg") ||
                !strcasecmp(dot, ".jpeg")))
        ext = dot;
    char *dir = logo_cache_dir();
    char buf[1300];
    snprintf(buf, sizeof buf, "%s/%016lx%s", dir, hash, ext);
    free(dir);
    return xstrdup(buf);
}
typedef struct {
    pid_t pid;
    int game_idx;
    char *tmp_path, *final_path;
} LogoFetch;
static LogoFetch logo_fetches[64];
static int nlogo_fetches = 0;
static int logo_tried[4096]; /* game indices already attempted this run */

/* library is about to be rebuilt (setup reload): in-flight fetches
 * still write their cache files, but their game indices no longer
 * name the same stations, and logo_tried indices are stale too */
static void logos_forget(void) {
    for (int i = 0; i < nlogo_fetches; i++)
        logo_fetches[i].game_idx = -1;
    memset(logo_tried, 0, sizeof logo_tried);
}

static void logos_kick(const Config *c) {
    if (!c->radio_logos || !bin_found("curl")) return;
    int active = 0;
    for (int i = 0; i < nlogo_fetches; i++)
        if (logo_fetches[i].pid > 0) active++;
    for (int i = 0; i < ngames && active < 4; i++) {
        Game *g = &games[i];
        if (!g->is_radio || !g->radio_logo_url || g->art_path) continue;
        if (i < 4096 && logo_tried[i]) continue;
        if (nlogo_fetches >= 64) return;
        char *final_path = logo_cache_path(g->radio_logo_url);
        if (file_exists(final_path)) {
            g->art_path = final_path;
            continue;
        }
        char *dir = logo_cache_dir();
        char cmd[1400];
        snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir);
        if (system(cmd) != 0) {}
        free(dir);
        char tmp_path[1400];
        snprintf(tmp_path, sizeof tmp_path, "%s.part%ld", final_path,
                 (long)getpid());
        pid_t pid = fork();
        if (pid == 0) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
            }
            execlp("curl", "curl", "-fsSL", "--max-time", "20",
                   "-A", "divan radio logo fetch", "-o", tmp_path,
                   g->radio_logo_url, (char *)NULL);
            _exit(127);
        }
        if (pid < 0) {
            free(final_path);
            return;
        }
        if (i < 4096) logo_tried[i] = 1;
        logo_fetches[nlogo_fetches].pid = pid;
        logo_fetches[nlogo_fetches].game_idx = i;
        logo_fetches[nlogo_fetches].tmp_path = xstrdup(tmp_path);
        logo_fetches[nlogo_fetches].final_path = final_path;
        nlogo_fetches++;
        active++;
    }
}

/* reap finished logo fetches, compacting the table so the cap is on
 * concurrent fetches, not lifetime fetches; swap art in; start queued */
static void logos_poll(const Config *c) {
    int changed = 0;
    for (int i = 0; i < nlogo_fetches; i++) {
        LogoFetch *lf = &logo_fetches[i];
        int status = 0;
        pid_t r = waitpid(lf->pid, &status, WNOHANG);
        if (r != lf->pid && r >= 0) continue;
        changed = 1;
        struct stat st;
        if (r == lf->pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
            stat(lf->tmp_path, &st) == 0 && st.st_size > 0 &&
            rename(lf->tmp_path, lf->final_path) == 0) {
            if (lf->game_idx >= 0 && lf->game_idx < ngames &&
                !games[lf->game_idx].art_path)
                games[lf->game_idx].art_path = xstrdup(lf->final_path);
        } else {
            unlink(lf->tmp_path);
        }
        free(lf->tmp_path);
        free(lf->final_path);
        logo_fetches[i] = logo_fetches[--nlogo_fetches];
        i--;
    }
    if (changed) logos_kick(c);
}

static int load_radio_playlist(const Config *c) {
    char *path = NULL;
    if (c->radio_playlist && *c->radio_playlist) {
        path = expand_home(c->radio_playlist);
    } else {
        static const char *cands[] = {
            ".config/divan/radio.m3u", "gaming-radio.m3u",
            "Music/gaming-radio.m3u", "radio.m3u", NULL,
        };
        for (int i = 0; cands[i] && !path; i++) {
            char *cand = path_join(home_dir(), cands[i]);
            if (file_exists(cand)) path = cand;
            else free(cand);
        }
    }
    if (!path) return 0;
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "divan: radio playlist not readable: %s\n", path);
        free(path);
        return 0;
    }
    free(g_radio_playlist_path);
    g_radio_playlist_path = path;
    int count = 0;
    char *pend_name = NULL, *pend_group = NULL, *pend_logo = NULL;
    char *cur_group = NULL;
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' ||
                     line[n - 1] == ' ' || line[n - 1] == '\t'))
            line[--n] = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) continue;
        if (!strncasecmp(p, "#EXTINF", 7)) {
            free(pend_name);
            free(pend_group);
            free(pend_logo);
            pend_name = pend_group = pend_logo = NULL;
            pend_group = extinf_attr(p, "group-title");
            pend_logo = extinf_attr(p, "tvg-logo");
            /* name follows the first comma outside quotes */
            int in_q = 0;
            for (char *q = p; *q; q++) {
                if (*q == '"') in_q = !in_q;
                else if (*q == ',' && !in_q) {
                    pend_name = xstrdup(q + 1);
                    break;
                }
            }
            continue;
        }
        if (!strncasecmp(p, "#EXTGRP:", 8)) {
            free(cur_group);
            cur_group = xstrdup(p + 8);
            continue;
        }
        if (*p == '#') continue;
        /* a stream URL (or local audio file) */
        Game *g = game_new();
        g->is_radio = 1;
        g->radio_url = xstrdup(p);
        const char *grp = pend_group ? pend_group
                          : cur_group ? cur_group : "Radio";
        g->radio_group = xstrdup(grp);
        for (char *q = g->radio_group; *q; q++)
            if (*q == ',') *q = '/';
        g->name = pend_name && *pend_name ? pend_name : xstrdup(p);
        pend_name = NULL;
        g->platform = xstrdup(g->radio_group);
        {
            char cat[512];
            snprintf(cat, sizeof cat, "Radio: %s", g->radio_group);
            g->categories = xstrdup(cat);
        }
        g->runner = xstrdup("mpv");
        if (pend_logo && *pend_logo) {
            if (!strncasecmp(pend_logo, "http://", 7) ||
                !strncasecmp(pend_logo, "https://", 8)) {
                g->radio_logo_url = xstrdup(pend_logo);
                char *cached = logo_cache_path(pend_logo);
                if (file_exists(cached)) g->art_path = cached;
                else free(cached);
            } else {
                char *logo = expand_home(pend_logo);
                if (file_exists(logo)) g->art_path = logo;
                else free(logo);
            }
        }
        free(pend_group);
        free(pend_logo);
        pend_group = pend_logo = NULL;
        if (local_fav_contains(g)) g->favorite = 1;
        count++;
    }
    free(pend_name);
    free(pend_group);
    free(pend_logo);
    free(cur_group);
    fclose(f);
    return count;
}

/* mpv playback state */
static pid_t mpv_pid = -1;
static char mpv_sock[128] = "";
static int radio_idx = -1; /* games[] index now playing, -1 = none */
static int radio_paused = 0;
static int radio_volume = 80;
static char radio_title[256] = "";
static char radio_status[160] = "";

static void radio_stop(void) {
    if (mpv_pid > 0) {
        kill(mpv_pid, SIGTERM);
        for (int i = 0; i < 50; i++) {
            if (waitpid(mpv_pid, NULL, WNOHANG) == mpv_pid) break;
            struct timespec ts = {0, 20000000};
            nanosleep(&ts, NULL);
        }
        kill(mpv_pid, SIGKILL);
        waitpid(mpv_pid, NULL, 0);
        mpv_pid = -1;
    }
    if (mpv_sock[0]) unlink(mpv_sock);
    radio_idx = -1;
    radio_paused = 0;
    radio_title[0] = 0;
}

/* one JSON command to mpv's IPC socket; returns malloc'd reply or NULL */
static char *radio_ipc(const char *json) {
    if (mpv_pid <= 0 || !mpv_sock[0]) return NULL;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", mpv_sock);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return NULL;
    }
    struct timeval tv = {0, 300000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char msg[512];
    int mlen = snprintf(msg, sizeof msg, "%s\n", json);
    if (write(fd, msg, (size_t)mlen) < 0) {
        close(fd);
        return NULL;
    }
    char *reply = malloc(4096);
    ssize_t got = read(fd, reply, 4095);
    close(fd);
    if (got <= 0) {
        free(reply);
        return NULL;
    }
    reply[got] = 0;
    return reply;
}

static void radio_play(const Config *c, int game_idx) {
    Game *g = &games[game_idx];
    radio_stop();
    if (!bin_found(c->mpv_bin)) {
        snprintf(radio_status, sizeof radio_status,
                 "mpv not found (%s) - install mpv or set mpv_bin in setup",
                 c->mpv_bin);
        return;
    }
    snprintf(mpv_sock, sizeof mpv_sock, "/tmp/divan-mpv-%ld.sock",
             (long)getpid());
    unlink(mpv_sock);
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
        }
        char ipc[160], vol[32];
        snprintf(ipc, sizeof ipc, "--input-ipc-server=%s", mpv_sock);
        snprintf(vol, sizeof vol, "--volume=%d", radio_volume);
        execlp(c->mpv_bin, c->mpv_bin, "--no-video", "--really-quiet",
               "--cache=yes", ipc, vol, g->radio_url, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) {
        snprintf(radio_status, sizeof radio_status, "could not start mpv");
        return;
    }
    mpv_pid = pid;
    radio_idx = game_idx;
    radio_paused = 0;
    radio_title[0] = 0;
    snprintf(radio_status, sizeof radio_status, "Connecting...");
}

static void radio_toggle_pause(void) {
    if (mpv_pid <= 0) return;
    char *r = radio_ipc("{\"command\":[\"cycle\",\"pause\"]}");
    free(r);
    radio_paused = !radio_paused;
}

static void radio_set_volume(int delta) {
    radio_volume += delta;
    if (radio_volume < 0) radio_volume = 0;
    if (radio_volume > 100) radio_volume = 100;
    if (mpv_pid > 0) {
        char cmd[96];
        snprintf(cmd, sizeof cmd,
                 "{\"command\":[\"set_property\",\"volume\",%d]}",
                 radio_volume);
        free(radio_ipc(cmd));
    }
    snprintf(radio_status, sizeof radio_status, "Volume %d%%", radio_volume);
}

/* reap mpv if it exited; refresh stream title + pause state ~1x/sec */
static void radio_poll(void) {
    if (mpv_pid <= 0) return;
    if (waitpid(mpv_pid, NULL, WNOHANG) == mpv_pid) {
        mpv_pid = -1;
        radio_idx = -1;
        radio_paused = 0;
        radio_title[0] = 0;
        snprintf(radio_status, sizeof radio_status, "Stream ended");
        return;
    }
    static long last = 0;
    long now = (long)time(NULL);
    if (now == last) return;
    last = now;
    char *r = radio_ipc("{\"command\":[\"get_property\",\"media-title\"]}");
    if (r) {
        char *d = strstr(r, "\"data\":\"");
        if (d) {
            d += 8;
            size_t n = 0;
            while (*d && *d != '"' && n + 1 < sizeof radio_title) {
                if (*d == '\\' && d[1]) d++;
                radio_title[n++] = *d++;
            }
            radio_title[n] = 0;
            if (!strcmp(radio_title, games[radio_idx].radio_url))
                radio_title[0] = 0;
        }
        free(r);
    }
    r = radio_ipc("{\"command\":[\"get_property\",\"pause\"]}");
    if (r) {
        if (strstr(r, "\"data\":true")) radio_paused = 1;
        else if (strstr(r, "\"data\":false")) radio_paused = 0;
        free(r);
    }
    if (radio_title[0] || !radio_paused)
        snprintf(radio_status, sizeof radio_status, "%s",
                 radio_paused ? "Paused" : "Playing");
}

/* ------------------------------------------------------------------ */
/* retroarch history                                                   */

/* minimal JSON string extraction: find "key": "value" occurrences */
static char *json_str_after(const char *p, const char *key, const char **next) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *k = strstr(p, pat);
    if (!k) return NULL;
    k += strlen(pat);
    while (*k && *k != ':') k++;
    if (*k != ':') return NULL;
    k++;
    while (*k && isspace((unsigned char)*k)) k++;
    if (*k != '"') return NULL;
    k++;
    /* collect with unescaping */
    size_t cap = 256, n = 0;
    char *out = malloc(cap);
    while (*k && *k != '"') {
        char ch = *k++;
        if (ch == '\\' && *k) {
            char e = *k++;
            switch (e) {
                case 'n': ch = '\n'; break;
                case 't': ch = '\t'; break;
                case 'r': ch = '\r'; break;
                case 'u': {
                    unsigned code = 0;
                    for (int i = 0; i < 4 && isxdigit((unsigned char)*k); i++, k++)
                        code = code * 16 + (isdigit((unsigned char)*k)
                                                ? *k - '0'
                                                : tolower((unsigned char)*k) - 'a' + 10);
                    if (code < 0x80) {
                        ch = (char)code;
                    } else { /* encode UTF-8 */
                        if (n + 4 >= cap) { cap *= 2; out = realloc(out, cap); }
                        if (code < 0x800) {
                            out[n++] = (char)(0xC0 | (code >> 6));
                            out[n++] = (char)(0x80 | (code & 0x3F));
                        } else {
                            out[n++] = (char)(0xE0 | (code >> 12));
                            out[n++] = (char)(0x80 | ((code >> 6) & 0x3F));
                            out[n++] = (char)(0x80 | (code & 0x3F));
                        }
                        continue;
                    }
                    break;
                }
                default: ch = e; break;
            }
        }
        if (n + 2 >= cap) { cap *= 2; out = realloc(out, cap); }
        out[n++] = ch;
    }
    out[n] = 0;
    if (next) *next = k;
    return out;
}

static char *stem_of(const char *path) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *hash = strchr(base, '#');
    const char *dot = strrchr(base, '.');
    const char *end = hash ? hash : (dot && dot > base ? dot : base + strlen(base));
    return xstrndup(base, (size_t)(end - base));
}

static int load_retroarch_history(const Config *c) {
    char *lpl = path_join(c->retroarch_dir, "playlists/content_history.lpl");
    FILE *f = fopen(lpl, "rb");
    free(lpl);
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 64 * 1024 * 1024) { fclose(f); return 0; }
    char *buf = malloc(size + 1);
    if (fread(buf, 1, size, f) != (size_t)size) { fclose(f); free(buf); return 0; }
    buf[size] = 0;
    fclose(f);

    int count = 0;
    const char *p = buf;
    while (1) {
        const char *next = NULL;
        char *path = json_str_after(p, "path", &next);
        if (!path) break;
        p = next;
        char *label = json_str_after(p, "label", &next);
        if (label) p = next;
        char *core = json_str_after(p, "core_path", &next);
        if (core) p = next;
        char *core_name = json_str_after(p, "core_name", &next);
        if (core_name) p = next;
        if (!core || !strcmp(core, "DETECT") || !*path) {
            free(path); free(label); free(core); free(core_name);
            continue;
        }
        /* dedup by content path */
        int dup = 0;
        for (int i = 0; i < ngames; i++)
            if (games[i].is_retroarch && games[i].ra_content &&
                !strcmp(games[i].ra_content, path)) { dup = 1; break; }
        if (dup) { free(path); free(label); free(core); free(core_name); continue; }
        Game *g = game_new();
        g->is_retroarch = 1;
        g->name = (label && *label) ? label : stem_of(path);
        if (label && *label) { /* label used */ } else free(label);
        g->slug = NULL;
        g->runner = xstrdup("retroarch");
        g->platform = core_name ? core_name : xstrdup("RetroArch");
        g->ra_core = core;
        g->ra_content = path;
        g->categories = xstrdup("RetroArch History");
        if (local_fav_contains(g)) g->favorite = 1;
        g->lastplayed = 2000000000L - count; /* history order = recency */
        /* borrow coverart from a same-named lutris game */
        for (int i = 0; i < ngames - 1; i++)
            if (!games[i].is_retroarch && games[i].art_path &&
                !strcasecmp(games[i].name, g->name)) {
                g->art_path = xstrdup(games[i].art_path);
                break;
            }
        count++;
        if (count >= 200) break;
    }
    free(buf);
    return count;
}

/* ------------------------------------------------------------------ */
/* launching                                                           */

/* split an args string respecting simple quotes */
static int split_args(const char *s, char **argv, int max) {
    int n = 0;
    const char *p = s;
    while (*p && n < max) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char buf[1024];
        size_t bi = 0;
        char quote = 0;
        while (*p && (quote || !isspace((unsigned char)*p))) {
            if (quote && *p == quote) { quote = 0; p++; continue; }
            if (!quote && (*p == '"' || *p == '\'')) { quote = *p++; continue; }
            if (*p == '\\' && p[1]) p++;
            if (bi + 1 < sizeof buf) buf[bi++] = *p;
            p++;
        }
        buf[bi] = 0;
        argv[n++] = xstrdup(buf);
    }
    return n;
}

/* read exe/args/working_dir from a lutris game YAML (linux runner) */
static int yaml_linux_runner(const Config *c, const Game *g,
                             char **exe, char **args, char **workdir) {
    *exe = *args = *workdir = NULL;
    if (!g->configpath) return 0;
    char rel[512];
    snprintf(rel, sizeof rel, "games/%s.yml", g->configpath);
    char *path = path_join(c->lutris_config, rel);
    FILE *f = fopen(path, "r");
    free(path);
    if (!f) return 0;
    char line[2048];
    int in_game = 0;
    while (fgets(line, sizeof line, f)) {
        if (!isspace((unsigned char)line[0]) && line[0]) {
            in_game = !strncmp(line, "game:", 5);
            continue;
        }
        if (!in_game) continue;
        char *p = line;
        while (isspace((unsigned char)*p)) p++;
        struct { const char *k; char **dst; } fields[] = {
            {"exe:", exe}, {"args:", args}, {"working_dir:", workdir}};
        for (size_t i = 0; i < 3; i++) {
            size_t kl = strlen(fields[i].k);
            if (!strncmp(p, fields[i].k, kl)) {
                char *v = p + kl;
                while (isspace((unsigned char)*v)) v++;
                char *end = v + strlen(v);
                while (end > v && isspace((unsigned char)end[-1])) *--end = 0;
                if ((*v == '"' || *v == '\'') && end > v + 1 && end[-1] == *v) {
                    int sq = *v == '\'';
                    v++;
                    end[-1] = 0;
                    if (sq) { /* YAML '' -> ' */
                        char *r = v, *w = v;
                        while (*r) {
                            if (r[0] == '\'' && r[1] == '\'') r++;
                            *w++ = *r++;
                        }
                        *w = 0;
                    }
                }
                free(*fields[i].dst);
                *fields[i].dst = xstrdup(v);
            }
        }
    }
    fclose(f);
    return *exe && **exe;
}

static void launch_game(const Config *c, SDL_Window *win,
                        SDL_GameController **pad, Game *g) {
    char *argv[64];
    int argc = 0;
    char *exe = NULL, *args = NULL, *workdir = NULL;
    char rungame[64];
    if (g->is_retroarch) {
        argv[argc++] = c->retroarch_bin;
        argv[argc++] = "-L";
        argv[argc++] = g->ra_core;
        argv[argc++] = g->ra_content;
    } else if (g->runner && !strcmp(g->runner, "linux") &&
               yaml_linux_runner(c, g, &exe, &args, &workdir)) {
        /* direct exec: no lutris process in between */
        argv[argc++] = exe;
        if (args) argc += split_args(args, argv + argc, 60 - argc);
    } else {
        /* wine/libretro/etc: let lutris run its runner */
        snprintf(rungame, sizeof rungame, "lutris:rungameid/%ld", g->id);
        argv[argc++] = c->lutris_bin;
        argv[argc++] = rungame;
    }
    argv[argc] = NULL;
    /* RetroArch-history entries carry no working_dir; cores like
     * linuxloader load game data relative to cwd, so run from the
     * content's directory (divan's own cwd made VF5 exit(1)). */
    if (g->is_retroarch && g->ra_content) {
        const char *slash = strrchr(g->ra_content, '/');
        if (slash && slash != g->ra_content)
            workdir = xstrndup(g->ra_content,
                               (size_t)(slash - g->ra_content));
    }
    if (workdir) {
        char *expanded = expand_home(workdir);
        free(workdir);
        workdir = expanded;
    }
    if (exe) {
        char *expanded = expand_home(exe);
        free(exe);
        exe = expanded;
        argv[0] = exe;
    }
    fprintf(stderr, "divan: launching %s (cwd %s):", g->name,
            workdir ? workdir : ".");
    for (int i = 0; i < argc; i++) fprintf(stderr, " %s", argv[i]);
    fprintf(stderr, "\n");
    /* Drop input queued up to the launch press, then hide. While the
     * game runs we block in waitpid and SDL does not poll, so every
     * pad/key press during play -- including the combo used to exit
     * RetroArch -- queues in the kernel/SDL. Without flushing on
     * return, divan replays that burst: Start quits divan, B goes
     * back, A relaunches the game. That was the unclean exit. */
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
    SDL_HideWindow(win);
    char logpath[1200];
    {
        const char *xdg = getenv("XDG_CACHE_HOME");
        char dir[1100], cmd[1300];
        if (xdg && *xdg) snprintf(dir, sizeof dir, "%s/divan", xdg);
        else snprintf(dir, sizeof dir, "%s/.cache/divan", home_dir());
        snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir);
        if (system(cmd) != 0) {}
        snprintf(logpath, sizeof logpath, "%s/last-launch.log", dir);
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (workdir && *workdir) { if (chdir(workdir) != 0) {} }
        else if (g->directory && *g->directory) {
            char *d = expand_home(g->directory);
            if (chdir(d) != 0) {}
            free(d);
        }
        int logfd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    if (pid > 0) {
        int status;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (WIFEXITED(status)) {
            fprintf(stderr, "divan: %s exited (%d)\n", g->name,
                    WEXITSTATUS(status));
            if (WEXITSTATUS(status) != 0)
                snprintf(radio_status, sizeof radio_status,
                         "%s exited (%d) - see %s", g->name,
                         WEXITSTATUS(status), logpath);
        } else if (WIFSIGNALED(status)) {
            fprintf(stderr, "divan: %s killed by signal %d\n", g->name,
                    WTERMSIG(status));
            snprintf(radio_status, sizeof radio_status,
                     "%s killed by signal %d - see %s", g->name,
                     WTERMSIG(status), logpath);
        }
    }
    /* Let the game window finish tearing down, discard everything
     * that queued while it ran, then take the screen back. */
    {
        struct timespec ts = {0, 150000000};
        nanosleep(&ts, NULL);
    }
    SDL_PumpEvents();
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
    SDL_ShowWindow(win);
    if (c->fullscreen)
        SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN_DESKTOP);
    SDL_RaiseWindow(win);
    SDL_SetWindowInputFocus(win);
    /* The game may have grabbed the pad; SDL can report it removed
     * while we were blocked. Reopen whatever controller is present
     * so the pad works on return instead of divan looking hung. */
    if (*pad && !SDL_GameControllerGetAttached(*pad)) {
        SDL_GameControllerClose(*pad);
        *pad = NULL;
    }
    if (!*pad) {
        SDL_PumpEvents();
        for (int i = 0; i < SDL_NumJoysticks(); i++)
            if (SDL_IsGameController(i)) {
                *pad = SDL_GameControllerOpen(i);
                if (*pad) break;
            }
    }
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
    free(exe); free(args); free(workdir);
}

/* ------------------------------------------------------------------ */
/* rendering                                                           */

static SDL_Renderer *ren = NULL;
static long tex_tick = 0;
#define TEX_CACHE_CAP 64

static const SDL_Color COL_BG = {16, 16, 20, 255};
static const SDL_Color COL_PANEL = {28, 28, 36, 255};
static const SDL_Color COL_TEXT = {232, 230, 227, 255};
static const SDL_Color COL_MUTED = {138, 135, 148, 255};
static const SDL_Color COL_ACCENT = {232, 168, 124, 255}; /* peach */

/* text via stb_truetype baked atlas (ASCII 32..127; other codepoints
 * render as '?'), so SDL2_ttf is not a dependency */
typedef struct {
    stbtt_bakedchar glyphs[96];
    SDL_Texture *atlas;
    int size;
} Font;
static Font font_title, font_tab, font_meta, font_label, font_hint;
static unsigned char *font_file = NULL;

static int font_load(Font *f, float px) {
    static unsigned char bitmap[512 * 512];
    f->size = (int)px;
    stbtt_BakeFontBitmap(font_file, 0, px, bitmap, 512, 512, 32, 96,
                         f->glyphs);
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(
        0, 512, 512, 32, SDL_PIXELFORMAT_RGBA32);
    if (!s) return 0;
    unsigned char *dst = s->pixels;
    for (int i = 0; i < 512 * 512; i++) {
        dst[i * 4 + 0] = 255;
        dst[i * 4 + 1] = 255;
        dst[i * 4 + 2] = 255;
        dst[i * 4 + 3] = bitmap[i];
    }
    f->atlas = SDL_CreateTextureFromSurface(ren, s);
    SDL_FreeSurface(s);
    if (f->atlas) SDL_SetTextureBlendMode(f->atlas, SDL_BLENDMODE_BLEND);
    return f->atlas != NULL;
}

static int utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    if (!*s) return 0;
    if (*s < 0x80) { *p += 1; return *s; }
    int cp, n;
    if ((*s & 0xE0) == 0xC0) { cp = *s & 0x1F; n = 1; }
    else if ((*s & 0xF0) == 0xE0) { cp = *s & 0x0F; n = 2; }
    else if ((*s & 0xF8) == 0xF0) { cp = *s & 0x07; n = 3; }
    else { *p += 1; return '?'; }
    for (int i = 0; i < n; i++) {
        if ((s[1 + i] & 0xC0) != 0x80) { *p += 1; return '?'; }
        cp = (cp << 6) | (s[1 + i] & 0x3F);
    }
    *p += n + 1;
    return cp;
}

static int text_width(Font *f, const char *text) {
    float w = 0;
    const char *p = text;
    int cp;
    while ((cp = utf8_next(&p)) != 0) {
        if (cp < 32 || cp > 127) cp = '?';
        w += f->glyphs[cp - 32].xadvance;
    }
    return (int)w;
}

/* draw at (x, y) top-left; returns width */
static int draw_text(Font *f, const char *text, int x, int y,
                     SDL_Color color) {
    SDL_SetTextureColorMod(f->atlas, color.r, color.g, color.b);
    SDL_SetTextureAlphaMod(f->atlas, color.a);
    float cx = (float)x, cy = (float)y + f->size * 0.8f;
    const char *p = text;
    int cp;
    while ((cp = utf8_next(&p)) != 0) {
        if (cp < 32 || cp > 127) cp = '?';
        stbtt_aligned_quad q;
        stbtt_GetBakedQuad(f->glyphs, 512, 512, cp - 32, &cx, &cy, &q, 1);
        SDL_Rect src = {(int)(q.s0 * 512), (int)(q.t0 * 512),
                        (int)((q.s1 - q.s0) * 512), (int)((q.t1 - q.t0) * 512)};
        SDL_Rect dst = {(int)q.x0, (int)q.y0, (int)(q.x1 - q.x0),
                        (int)(q.y1 - q.y0)};
        if (src.w > 0 && src.h > 0)
            SDL_RenderCopy(ren, f->atlas, &src, &dst);
    }
    return (int)(cx - x);
}

/* decode + downscale coverart to tile width, cache as texture */
static SDL_Texture *cover_texture(Game *g, int tile_w) {
    g->tex_used = ++tex_tick;
    if (g->tex) return g->tex;
    if (!g->art_path) return NULL;
    int w, h, comp;
    unsigned char *img = stbi_load(g->art_path, &w, &h, &comp, 4);
    if (!img) return NULL;
    int tw = tile_w, th = h * tile_w / (w ? w : 1);
    if (th < 1) th = 1;
    if (th > tile_w * 2) th = tile_w * 2;
    unsigned char *small = malloc((size_t)tw * th * 4);
    for (int y = 0; y < th; y++) {
        int sy = y * h / th;
        for (int x = 0; x < tw; x++) {
            int sx = x * w / tw;
            memcpy(small + ((size_t)y * tw + x) * 4,
                   img + ((size_t)sy * w + sx) * 4, 4);
        }
    }
    stbi_image_free(img);
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(
        small, tw, th, 32, tw * 4, SDL_PIXELFORMAT_RGBA32);
    if (s) {
        g->tex = SDL_CreateTextureFromSurface(ren, s);
        SDL_FreeSurface(s);
    }
    free(small);
    /* LRU eviction */
    int cached = 0;
    for (int i = 0; i < ngames; i++) if (games[i].tex) cached++;
    while (cached > TEX_CACHE_CAP) {
        Game *oldest = NULL;
        for (int i = 0; i < ngames; i++)
            if (games[i].tex && &games[i] != g &&
                (!oldest || games[i].tex_used < oldest->tex_used))
                oldest = &games[i];
        if (!oldest) break;
        SDL_DestroyTexture(oldest->tex);
        oldest->tex = NULL;
        if (oldest->label) {
            SDL_DestroyTexture(oldest->label);
            oldest->label = NULL;
        }
        cached--;
    }
    return g->tex;
}

static void fill_rect(int x, int y, int w, int h, SDL_Color c) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    SDL_Rect r = {x, y, w, h};
    SDL_RenderFillRect(ren, &r);
}
static void stroke_rect(int x, int y, int w, int h, SDL_Color c, int thick) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    for (int i = 0; i < thick; i++) {
        SDL_Rect r = {x + i, y + i, w - 2 * i, h - 2 * i};
        SDL_RenderDrawRect(ren, &r);
    }
}

/* placeholder tile: initial letter on panel color, hashed hue band */
static void draw_placeholder(Game *g, SDL_Rect r) {
    fill_rect(r.x, r.y, r.w, r.h, COL_PANEL);
    unsigned hash = 5381;
    for (const char *p = g->name; *p; p++) hash = hash * 33 + (unsigned char)*p;
    SDL_Color band = {(Uint8)(90 + hash % 90), (Uint8)(70 + (hash >> 8) % 70),
                      (Uint8)(90 + (hash >> 16) % 90), 255};
    fill_rect(r.x, r.y + r.h - 10, r.w, 10, band);
    char initial[2] = {(char)toupper((unsigned char)g->name[0]), 0};
    int w = text_width(&font_title, initial);
    draw_text(&font_title, initial, r.x + (r.w - w) / 2,
              r.y + (r.h - font_title.size) / 2, COL_MUTED);
}


/* generated station graphics: hashed gradient, equalizer bars,
 * initials, group band. Deterministic per station name+group, so a
 * playlist entry always looks the same without any image files. */
static void draw_radio_tile(Game *g, SDL_Rect r, int playing, int paused) {
    unsigned hash = 5381;
    for (const char *p = g->name; *p; p++) hash = hash * 33 + (unsigned char)*p;
    for (const char *p = g->radio_group; p && *p; p++)
        hash = hash * 33 + (unsigned char)*p;
    int hue = (int)(hash % 360);
    /* hsl -> rgb, muted couch palette */
    float h6 = hue / 60.0f, sat = 0.42f, lig = 0.30f;
    float c = (1 - fabsf(2 * lig - 1)) * sat;
    float x = c * (1 - fabsf(fmodf(h6, 2.0f) - 1));
    float m = lig - c / 2, rr = 0, gg = 0, bb = 0;
    if (h6 < 1) { rr = c; gg = x; }
    else if (h6 < 2) { rr = x; gg = c; }
    else if (h6 < 3) { gg = c; bb = x; }
    else if (h6 < 4) { gg = x; bb = c; }
    else if (h6 < 5) { rr = x; bb = c; }
    else { rr = c; bb = x; }
    SDL_Color top = {(Uint8)((rr + m) * 255), (Uint8)((gg + m) * 255),
                     (Uint8)((bb + m) * 255), 255};
    SDL_Color bot = {(Uint8)(top.r * 0.35f), (Uint8)(top.g * 0.35f),
                     (Uint8)(top.b * 0.45f + 12), 255};
    for (int y = 0; y < r.h; y++) {
        float t = r.h > 1 ? (float)y / (r.h - 1) : 0;
        SDL_Color col = {(Uint8)(top.r + (bot.r - top.r) * t),
                         (Uint8)(top.g + (bot.g - top.g) * t),
                         (Uint8)(top.b + (bot.b - top.b) * t), 255};
        fill_rect(r.x, r.y + y, r.w, 1, col);
    }
    /* equalizer bars across the lower third */
    int bars = 9, bw = r.w / (bars * 2);
    if (bw < 3) bw = 3;
    int base = r.y + r.h - r.h / 6;
    unsigned bh = hash;
    for (int i = 0; i < bars; i++) {
        bh = bh * 1103515245 + 12345;
        int bhgt = (int)((bh >> 16) % (unsigned)(r.h / 3 + 1)) + r.h / 12;
        SDL_Color bar = {255, 255, 255, 255};
        bar.r = (Uint8)(top.r + (255 - top.r) * 0.45f);
        bar.g = (Uint8)(top.g + (255 - top.g) * 0.45f);
        bar.b = (Uint8)(top.b + (255 - top.b) * 0.45f);
        fill_rect(r.x + bw / 2 + i * bw * 2, base - bhgt, bw, bhgt, bar);
    }
    /* initials of the first two words */
    char initials[3] = {0, 0, 0};
    int ni = 0;
    for (const char *p = g->name; *p && ni < 2; p++) {
        if (isalnum((unsigned char)*p) &&
            (p == g->name || p[-1] == ' ' || p[-1] == '-'))
            initials[ni++] = (char)toupper((unsigned char)*p);
    }
    if (!ni) initials[0] = '?';
    int w = text_width(&font_title, initials);
    draw_text(&font_title, initials, r.x + (r.w - w) / 2,
              r.y + r.h / 5, COL_TEXT);
    /* group band at the bottom */
    fill_rect(r.x, r.y + r.h - 26, r.w, 26, COL_PANEL);
    SDL_Rect clip = {r.x + 8, r.y + r.h - 26, r.w - 16, 26};
    SDL_RenderSetClipRect(ren, &clip);
    draw_text(&font_hint, g->radio_group, r.x + 8, r.y + r.h - 23,
              COL_MUTED);
    SDL_RenderSetClipRect(ren, NULL);
    if (playing) {
        /* play triangle / pause bars, top-left, peach */
        if (paused) {
            fill_rect(r.x + 10, r.y + 10, 6, 20, COL_ACCENT);
            fill_rect(r.x + 20, r.y + 10, 6, 20, COL_ACCENT);
        } else {
            for (int i = 0; i < 10; i++)
                fill_rect(r.x + 10 + i, r.y + 10 + i, 2, 20 - 2 * i,
                          COL_ACCENT);
        }
        stroke_rect(r.x, r.y, r.w, r.h, COL_ACCENT, 2);
    }
}


/* ---- data cards: Wikipedia extract + Wikidata genre/developer ----
 * Fetched in the background by an embedded python3 helper (written to
 * ~/.cache/divan/fetch-card.py), cached per game at
 * ~/.cache/divan/cards/<hash>.json. Open sources only: Wikipedia
 * (CC BY-SA) and Wikidata (CC0). A miss caches {} so it is not
 * retried every run. */
static int bin_found(const char *name);
static const char *CARD_HELPER =

    "#!/usr/bin/env python3\n"
    "# divan data-card fetcher: Wikipedia extract + Wikidata genre/developer.\n"
    "# Usage: fetch-card.py \"Game Name\" outfile.json\n"
    "import json, sys, urllib.parse, urllib.request\n"
    "\n"
    "UA = {\"User-Agent\": \"divan-couch-ui/1.0 (personal game library)\"}\n"
    "\n"
    "def get(url):\n"
    "    req = urllib.request.Request(url, headers=UA)\n"
    "    with urllib.request.urlopen(req, timeout=15) as r:\n"
    "        return json.load(r)\n"
    "\n"
    "def main():\n"
    "    name, out = sys.argv[1], sys.argv[2]\n"
    "    card = {}\n"
    "    try:\n"
    "        q = urllib.parse.quote(name + \" video game\")\n"
    "        d = get(\"https://en.wikipedia.org/w/api.php?action=query\"\n"
    "                \"&format=json&generator=search&gsrsearch=\" + q +\n"
    "                \"&gsrlimit=1&prop=extracts|pageprops&exintro=1\"\n"
    "                \"&explaintext=1&exsentences=3\")\n"
    "        pages = d.get(\"query\", {}).get(\"pages\", {})\n"
    "        page = next(iter(pages.values()), {})\n"
    "        title = page.get(\"title\", \"\")\n"
    "        extract = (page.get(\"extract\") or \"\").strip()\n"
    "        # require some title overlap so wrong articles don't stick\n"
    "        norm = lambda s: \"\".join(c for c in s.lower() if c.isalnum())\n"
    "        digits = lambda s: [c for c in s if c.isdigit()]\n"
    "        if title and digits(name) == digits(title) and \\\n"
    "           (norm(name)[:12] in norm(title) or\n"
    "            norm(title)[:12] in norm(name)):\n"
    "            card[\"title\"] = title\n"
    "            card[\"extract\"] = extract[:900]\n"
    "            card[\"url\"] = \"https://en.wikipedia.org/wiki/\" + \\\n"
    "                urllib.parse.quote(title.replace(\" \", \"_\"))\n"
    "            qid = page.get(\"pageprops\", {}).get(\"wikibase_item\")\n"
    "            if qid:\n"
    "                e = get(\"https://www.wikidata.org/wiki/Special:\"\n"
    "                        \"EntityData/\" + qid + \".json\")\n"
    "                claims = e[\"entities\"][qid].get(\"claims\", {})\n"
    "                def ids(prop):\n"
    "                    out_ids = []\n"
    "                    for c in claims.get(prop, []):\n"
    "                        try:\n"
    "                            out_ids.append(c[\"mainsnak\"][\"datavalue\"]\n"
    "                                           [\"value\"][\"id\"])\n"
    "                        except Exception:\n"
    "                            pass\n"
    "                    return out_ids\n"
    "                genre_ids, dev_ids = ids(\"P136\"), ids(\"P178\")\n"
    "                want = genre_ids + dev_ids\n"
    "                if want:\n"
    "                    lab = get(\"https://www.wikidata.org/w/api.php\"\n"
    "                              \"?action=wbgetentities&format=json\"\n"
    "                              \"&props=labels&languages=en&ids=\" +\n"
    "                              \"|\".join(want))\n"
    "                    ents = lab.get(\"entities\", {})\n"
    "                    def label(i):\n"
    "                        return ents.get(i, {}).get(\"labels\", {}) \\\n"
    "                            .get(\"en\", {}).get(\"value\", \"\")\n"
    "                    card[\"genre\"] = \", \".join(\n"
    "                        x for x in (label(i) for i in genre_ids) if x)\n"
    "                    card[\"developer\"] = \", \".join(\n"
    "                        x for x in (label(i) for i in dev_ids) if x)\n"
    "                for c in claims.get(\"P577\", []):\n"
    "                    try:\n"
    "                        t = c[\"mainsnak\"][\"datavalue\"][\"value\"][\"time\"]\n"
    "                        card[\"year\"] = int(t[1:5])\n"
    "                        break\n"
    "                    except Exception:\n"
    "                        pass\n"
    "    except Exception:\n"
    "        card = {}\n"
    "    with open(out, \"w\") as f:\n"
    "        json.dump(card, f)\n"
    "\n"
    "if __name__ == \"__main__\":\n"
    "    main()\n";

static void cards_dir(char *out, size_t n) {
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && *xdg) snprintf(out, n, "%s/divan/cards", xdg);
    else snprintf(out, n, "%s/.cache/divan/cards", home_dir());
}

static void card_path(Game *g, char *out, size_t n) {
    char dir[1000];
    cards_dir(dir, sizeof dir);
    unsigned long h = 5381;
    for (const char *p = g->name; *p; p++) h = h * 33 + (unsigned char)*p;
    snprintf(out, n, "%s/%08lx.json", dir, h & 0xffffffffUL);
}

/* extract a JSON string value, unescaping the common sequences */
static char *json_str(const char *js, const char *key) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\": \"", key);
    const char *p = strstr(js, pat);
    if (!p) {
        snprintf(pat, sizeof pat, "\"%s\":\"", key);
        p = strstr(js, pat);
        if (!p) return NULL;
    }
    p += strlen(pat);
    char *out = malloc(strlen(p) + 1);
    char *w = out;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n' || *p == 't') *w++ = ' ';
            else if (*p == 'u') {
                /* \uXXXX: keep ASCII, drop the rest */
                unsigned cp = 0;
                for (int i = 1; i <= 4 && isxdigit((unsigned char)p[i]); i++)
                    cp = cp * 16 + (isdigit((unsigned char)p[i])
                                        ? p[i] - '0'
                                        : (tolower((unsigned char)p[i]) - 'a' + 10));
                p += 4;
                if (cp >= 32 && cp < 127) *w++ = (char)cp;
            } else *w++ = *p;
            p++;
        } else {
            /* keep UTF-8 bytes; the ASCII atlas shows ? for them */
            *w++ = *p++;
        }
    }
    *w = 0;
    if (!*out) { free(out); return NULL; }
    return out;
}

static int card_load(Game *g) {
    char path[1100];
    card_path(g, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char js[8192];
    size_t n = fread(js, 1, sizeof js - 1, f);
    fclose(f);
    js[n] = 0;
    free(g->card_extract);
    free(g->card_genre);
    free(g->card_developer);
    g->card_extract = json_str(js, "extract");
    g->card_genre = json_str(js, "genre");
    g->card_developer = json_str(js, "developer");
    const char *y = strstr(js, "\"year\":");
    g->card_year = y ? atoi(y + 7) : 0;
    g->card_state = 2;
    return 1;
}

typedef struct { pid_t pid; int game_idx; } CardFetch;
static CardFetch card_fetches[64];
static int ncard_fetches = 0;
static int cards_dirty_rail = 0;

/* library is about to be rebuilt (setup reload): in-flight fetches
 * still write their cache files, but their game indices no longer
 * name the same games, so reap them without loading */
static void cards_forget(void) {
    for (int i = 0; i < ncard_fetches; i++)
        card_fetches[i].game_idx = -1;
}

static void cards_poll(const Config *cfg) {
    if (!cfg->cards) return;
    /* reap finished fetches, compacting the table so the cap is on
     * concurrent fetches, not lifetime fetches */
    for (int i = 0; i < ncard_fetches; i++) {
        int status;
        pid_t r = waitpid(card_fetches[i].pid, &status, WNOHANG);
        if (r == card_fetches[i].pid || r < 0) {
            int idx = card_fetches[i].game_idx;
            if (idx >= 0 && idx < ngames) {
                Game *g = &games[idx];
                if (card_load(g) && g->card_genre)
                    cards_dirty_rail = 1;
                if (g->card_state == 1) g->card_state = 2;
            }
            card_fetches[i] = card_fetches[--ncard_fetches];
            i--;
        }
    }
    int active = 0;
    for (int i = 0; i < ncard_fetches; i++)
        if (card_fetches[i].pid > 0) active++;
    if (active >= 3) return;
    /* load cached cards, queue missing ones */
    for (int i = 0; i < ngames && active < 3; i++) {
        Game *g = &games[i];
        if (g->is_radio || g->card_state) continue;
        if (card_load(g)) {
            if (g->card_genre) cards_dirty_rail = 1;
            continue;
        }
        if (!bin_found("python3")) { g->card_state = 2; continue; }
        char dir[1000], helper[1100], out[1100], cmd[2400];
        cards_dir(dir, sizeof dir);
        snprintf(helper, sizeof helper, "%s/../fetch-card.py", dir);
        card_path(g, out, sizeof out);
        snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir);
        if (system(cmd) != 0) {}
        if (!file_exists(helper)) {
            FILE *f = fopen(helper, "w");
            if (!f) { g->card_state = 2; continue; }
            fputs(CARD_HELPER, f);
            fclose(f);
        }
        g->card_state = 1;
        pid_t pid = fork();
        if (pid == 0) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
            }
            execlp("python3", "python3", helper, g->name, out,
                   (char *)NULL);
            _exit(127);
        }
        if (pid > 0 && ncard_fetches < 64) {
            card_fetches[ncard_fetches].pid = pid;
            card_fetches[ncard_fetches].game_idx = i;
            ncard_fetches++;
            active++;
        } else {
            g->card_state = 2;
        }
    }
}

/* ------------------------------------------------------------------ */
/* UI state                                                            */

typedef struct {
    int cat;              /* rail index */
    int *view;            /* filtered game indices */
    int nview, view_cap;
    int focus;            /* index into view */
    float scroll;         /* animated scroll offset px */
    float focus_anim;     /* 0..1 pop animation */
    char search[64];
    int searching;        /* OSK open */
    int osk_x, osk_y;
    int radio_group;      /* 0 = all stations, else genre index + 1 */
    int sidebar_focus;    /* genre sidebar has input (Radio only) */
    int ambient;          /* guide-button ambient screen on/off */
    float ambient_anim;   /* 0..1 transition */
    int quit;
} UI;

/* radio genres in playlist order */
static char **radio_genres = NULL;
static int nradio_genres = 0;
static void build_radio_genres(void) {
    for (int i = 0; i < nradio_genres; i++) free(radio_genres[i]);
    free(radio_genres);
    radio_genres = NULL;
    nradio_genres = 0;
    for (int i = 0; i < ngames; i++) {
        if (!games[i].is_radio) continue;
        int seen = 0;
        for (int j = 0; j < nradio_genres; j++)
            if (!strcmp(radio_genres[j], games[i].radio_group)) seen = 1;
        if (!seen) {
            radio_genres = realloc(radio_genres,
                                   (nradio_genres + 1) * sizeof(char *));
            radio_genres[nradio_genres++] = xstrdup(games[i].radio_group);
        }
    }
}
static int in_radio(UI *ui) {
    return nrail && !strcmp(rail[ui->cat], "Radio");
}

static int game_in_category(Game *g, const char *cat) {
    if (!strcmp(cat, "All Games")) return !g->is_retroarch && !g->is_radio;
    if (!strcmp(cat, "Recent"))
        return !g->is_retroarch && !g->is_radio && g->lastplayed > 0;
    if (!strcmp(cat, "Favorites")) return g->favorite;
    if (!strcmp(cat, "RetroArch")) return g->is_retroarch;
    if (!strcmp(cat, "Radio")) return g->is_radio;
    if (g->is_radio) return 0;
    if (g->categories) {
        /* comma list membership */
        size_t cl = strlen(cat);
        const char *p = g->categories;
        while (*p) {
            const char *comma = strchr(p, ',');
            size_t len = comma ? (size_t)(comma - p) : strlen(p);
            if (len == cl && !strncmp(p, cat, cl)) return 1;
            if (!comma) break;
            p = comma + 1;
        }
    }
    if (!g->is_radio && g->card_genre) {
        /* genre rail entry (capitalised label, stored lowercase) */
        char *copy = xstrdup(g->card_genre);
        int hit = 0;
        for (char *tok = strtok(copy, ","); tok && !hit;
             tok = strtok(NULL, ",")) {
            while (*tok == ' ') tok++;
            if (strlen(tok) == strlen(cat) &&
                !strcasecmp(tok, cat))
                hit = 1;
        }
        free(copy);
        if (hit) return 1;
    }
    return 0;
}

static int cmp_recent(const void *a, const void *b) {
    long la = games[*(const int *)a].lastplayed;
    long lb = games[*(const int *)b].lastplayed;
    return (lb > la) - (lb < la);
}
static int cmp_name(const void *a, const void *b) {
    return strcasecmp(games[*(const int *)a].name, games[*(const int *)b].name);
}

static void rebuild_view(UI *ui) {
    ui->nview = 0;
    const char *cat = rail[ui->cat];
    for (int i = 0; i < ngames; i++) {
        Game *g = &games[i];
        if (!g->installed && !g->is_retroarch && !g->is_radio) continue;
        if (!game_in_category(g, cat)) continue;
        if (!strcmp(cat, "Radio") && ui->radio_group > 0 &&
            ui->radio_group - 1 < nradio_genres &&
            strcmp(g->radio_group, radio_genres[ui->radio_group - 1]))
            continue;
        if (ui->search[0] && !ci_contains(g->name, ui->search)) continue;
        if (ui->nview == ui->view_cap) {
            ui->view_cap = ui->view_cap ? ui->view_cap * 2 : 256;
            ui->view = realloc(ui->view, ui->view_cap * sizeof(int));
        }
        ui->view[ui->nview++] = i;
    }
    if (!strcmp(cat, "Recent") || !strcmp(cat, "RetroArch"))
        qsort(ui->view, ui->nview, sizeof(int), cmp_recent);
    else if (strcmp(cat, "Radio"))
        qsort(ui->view, ui->nview, sizeof(int), cmp_name);
    if (ui->focus >= ui->nview) ui->focus = ui->nview ? ui->nview - 1 : 0;
    if (ui->focus < 0) ui->focus = 0;
}

static void build_rail(void) {
    rail_add("Recent");
    rail_add("Favorites");
    rail_add("RetroArch");
    rail_add("All Games");
    build_radio_genres();
    if (nradio_genres) rail_add("Radio");
    /* lutris categories, then genres from data cards (>= 2 games) */
    for (int i = 0; i < ngames; i++) {
        if (!games[i].categories || games[i].is_retroarch ||
            games[i].is_radio) continue;
        char *copy = xstrdup(games[i].categories);
        for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ","))
            if (strcmp(tok, "RetroArch History")) rail_add(tok);
        free(copy);
    }
    for (int i = 0; i < ngames; i++) {
        if (!games[i].card_genre || games[i].is_radio) continue;
        char *copy = xstrdup(games[i].card_genre);
        for (char *tok = strtok(copy, ","); tok;
             tok = strtok(NULL, ",")) {
            while (*tok == ' ') tok++;
            if (!*tok) continue;
            int n = 0;
            for (int j = 0; j < ngames; j++)
                if (games[j].card_genre &&
                    strstr(games[j].card_genre, tok))
                    n++;
            if (n >= 2) {
                /* capitalise first letter for the rail */
                char label[256];
                snprintf(label, sizeof label, "%s", tok);
                label[0] = toupper((unsigned char)label[0]);
                rail_add(label);
            }
        }
        free(copy);
    }
}

/* ------------------------------------------------------------------ */
/* frame                                                               */

static const char *OSK_ROWS[] = {
    "1234567890",
    "qwertyuiop",
    "asdfghjkl-",
    "zxcvbnm .",
};
#define OSK_COLS 10
#define OSK_ROWS_N 4

/* ---- sky: time-of-day gradient, stars, live weather conditions ----
 * Weather comes from Open-Meteo (keyless) fetched with curl in the
 * background, cached at ~/.cache/divan/weather.json, refreshed every
 * 30 min. Location: weather_lat/weather_lon in config, else one
 * IP-geolocation lookup (ip-api.com) cached alongside. Offline or
 * disabled weather simply means a clear sky. */
static int wx_code = -1;      /* WMO weather code, -1 unknown */
static int wx_cloud = 0;      /* cloud cover % */
static double wx_temp = -999;  /* degrees C */
static const char *wx_condition(void) {
    switch (wx_code) {
    case 0: return "Clear sky";
    case 1: return "Mainly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing drizzle";
    case 61: return "Light rain";
    case 63: return "Rain";
    case 65: return "Heavy rain";
    case 66: case 67: return "Freezing rain";
    case 71: return "Light snow";
    case 73: return "Snow";
    case 75: return "Heavy snow";
    case 77: return "Snow grains";
    case 80: return "Light showers";
    case 81: return "Showers";
    case 82: return "Violent showers";
    case 85: case 86: return "Snow showers";
    case 95: return "Thunderstorm";
    case 96: case 99: return "Thunderstorm with hail";
    default: return "";
    }
}
static double wx_next_fetch = 0;
static pid_t wx_fetch_pid = -1;

static double now_sec(void) { return SDL_GetTicks() / 1000.0; }

static void weather_cache_path(char *out, size_t n) {
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && *xdg) snprintf(out, n, "%s/divan/weather.json", xdg);
    else snprintf(out, n, "%s/.cache/divan/weather.json", home_dir());
}

static double json_num(const char *js, const char *key, double dflt) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(js, pat);
    if (!p) return dflt;
    return strtod(p + strlen(pat), NULL);
}

static void weather_read_cache(void) {
    char path[1100];
    weather_cache_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char js[8192];
    size_t n = fread(js, 1, sizeof js - 1, f);
    fclose(f);
    js[n] = 0;
    const char *cur = strstr(js, "\"current\":");
    if (!cur) return;
    wx_code = (int)json_num(cur, "weather_code", -1);
    wx_cloud = (int)json_num(cur, "cloud_cover", 0);
    wx_temp = json_num(cur, "temperature_2m", -999);
}

static void weather_fetch(const Config *cfg) {
    char path[1100], dir[1000], cmd[2600];
    weather_cache_path(path, sizeof path);
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    /* one shell line: resolve coords (config or cached IP lookup),
     * then fetch Open-Meteo current conditions into the cache */
    snprintf(cmd, sizeof cmd,
             "mkdir -p '%s'; "
             "lat='%s'; lon='%s'; "
             "if [ -z \"$lat\" ]; then "
             "  if [ ! -s '%s/geo.json' ]; then "
             "    curl -s --max-time 10 'http://ip-api.com/json/?fields=lat,lon' "
             "      -o '%s/geo.json.part' && mv '%s/geo.json.part' '%s/geo.json'; "
             "  fi; "
             "  lat=$(sed -n 's/.*\"lat\":\\([0-9.-]*\\).*/\\1/p' '%s/geo.json'); "
             "  lon=$(sed -n 's/.*\"lon\":\\([0-9.-]*\\).*/\\1/p' '%s/geo.json'); "
             "fi; "
             "[ -n \"$lat\" ] && [ -n \"$lon\" ] && "
             "curl -s --max-time 15 "
             "'https://api.open-meteo.com/v1/forecast?latitude='\"$lat\""
             "'&longitude='\"$lon\""
             "'&current=temperature_2m,weather_code,cloud_cover' "
             "-o '%s.part' && grep -q weather_code '%s.part' && "
             "mv '%s.part' '%s'",
             dir,
             cfg->weather_lat ? cfg->weather_lat : "",
             cfg->weather_lon ? cfg->weather_lon : "",
             dir, dir, dir, dir, dir, dir, path, path, path, path);
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
        }
        execlp("sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    wx_fetch_pid = pid; /* reaped in weather_poll */
}

/* enabled separately from cfg->weather: the ambient screen shows
 * current conditions even when the sky itself ignores weather */
static void weather_poll(const Config *cfg, int enabled) {
    if (wx_fetch_pid > 0 &&
        waitpid(wx_fetch_pid, NULL, WNOHANG) != 0)
        wx_fetch_pid = -1;
    if (!enabled || wx_fetch_pid > 0) return;
    double t = now_sec();
    if (t < wx_next_fetch) return;
    wx_next_fetch = t + 30 * 60;
    weather_read_cache();
    weather_fetch(cfg);
    /* pick up the fresh cache shortly after the fetch lands */
    wx_next_fetch = t + 20;
    static int primed = 0;
    if (primed) wx_next_fetch = t + 30 * 60;
    primed = 1;
}

/* sky gradient keyframes by local hour: top, horizon */
typedef struct { double hour; SDL_Color top, hor; } SkyKey;
static const SkyKey SKY_KEYS[] = {
    {0.0,  {8, 10, 22, 255},    {18, 20, 36, 255}},   /* night */
    {5.0,  {10, 12, 28, 255},   {30, 30, 52, 255}},   /* pre-dawn */
    {6.5,  {38, 44, 78, 255},   {196, 118, 84, 255}}, /* sunrise */
    {8.0,  {36, 70, 116, 255},  {120, 150, 178, 255}},
    {13.0, {30, 76, 130, 255},  {110, 152, 190, 255}},/* day */
    {17.0, {34, 66, 112, 255},  {128, 140, 168, 255}},
    {18.75,{40, 42, 80, 255},   {206, 110, 76, 255}}, /* sunset */
    {20.0, {16, 18, 42, 255},   {62, 52, 84, 255}},   /* dusk */
    {22.0, {8, 10, 22, 255},    {18, 20, 36, 255}},
    {24.0, {8, 10, 22, 255},    {18, 20, 36, 255}},
};

static SDL_Color lerp_color(SDL_Color a, SDL_Color b, double k) {
    SDL_Color c = {(Uint8)(a.r + (b.r - a.r) * k),
                   (Uint8)(a.g + (b.g - a.g) * k),
                   (Uint8)(a.b + (b.b - a.b) * k), 255};
    return c;
}

/* darkness 0 (day) .. 1 (night) drives star visibility */
static double sky_darkness = 1.0;

static void draw_sky(const Config *cfg, int W, int H) {
    double hour = 0.0; /* midnight = plain night when realtime off */
    if (cfg->sky_realtime) {
        time_t tt = time(NULL);
        struct tm tmv;
        localtime_r(&tt, &tmv);
        hour = tmv.tm_hour + tmv.tm_min / 60.0 + tmv.tm_sec / 3600.0;
    }
    int i = 0;
    while (i < (int)(sizeof SKY_KEYS / sizeof *SKY_KEYS) - 2 &&
           hour > SKY_KEYS[i + 1].hour)
        i++;
    double span = SKY_KEYS[i + 1].hour - SKY_KEYS[i].hour;
    double k = span > 0 ? (hour - SKY_KEYS[i].hour) / span : 0;
    SDL_Color top = lerp_color(SKY_KEYS[i].top, SKY_KEYS[i + 1].top, k);
    SDL_Color hor = lerp_color(SKY_KEYS[i].hor, SKY_KEYS[i + 1].hor, k);
    int bands = 48;
    for (int b = 0; b < bands; b++) {
        SDL_Color c = lerp_color(top, hor, (double)b / (bands - 1));
        fill_rect(0, H * b / bands, W, H / bands + 1, c);
    }
    double lum = (top.r + top.g + top.b) / 3.0;
    sky_darkness = 1.0 - (lum - 13.0) / 70.0;
    if (sky_darkness < 0) sky_darkness = 0;
    if (sky_darkness > 1) sky_darkness = 1;
}

/* deterministic night sky: hashed star positions, slow drift,
 * sine twinkle, an occasional shooting star. */
static void draw_stars(int W, int H) {
    double vis = sky_darkness;
    if (wx_code >= 0) vis *= 1.0 - wx_cloud / 100.0 * 0.92;
    if (vis < 0.03) return;
    double t = now_sec();
    int n = W * H / 9000;
    if (n > 420) n = 420;
    for (int i = 0; i < n; i++) {
        unsigned h = (unsigned)i * 2654435761u;
        h ^= h >> 15;
        int x = (int)(h % (unsigned)W);
        int y = (int)((h >> 8) % (unsigned)H);
        double depth = ((h >> 16) % 100) / 100.0;
        x = (x + (int)(t * (1.0 + depth * 3.0))) % W;
        double phase = ((h >> 20) % 628) / 100.0;
        double speed = 0.4 + ((h >> 24) % 100) / 60.0;
        double tw = 0.55 + 0.45 * sin(t * speed + phase);
        double bright = (0.25 + 0.75 * depth) * tw * vis;
        int warm = (int)((h >> 28) & 1);
        SDL_Color c = {(Uint8)(30 + bright * (warm ? 205 : 175)),
                       (Uint8)(30 + bright * 195),
                       (Uint8)(40 + bright * (warm ? 170 : 220)), 255};
        int sz = depth > 0.85 ? 3 : depth > 0.55 ? 2 : 1;
        fill_rect(x, y, sz, sz, c);
        if (depth > 0.92 && tw > 0.92 && vis > 0.6) {
            fill_rect(x - 3, y + 1, 3, 1, c);
            fill_rect(x + 3, y + 1, 3, 1, c);
            fill_rect(x + 1, y - 3, 1, 3, c);
            fill_rect(x + 1, y + 3, 1, 3, c);
        }
    }
    double cycle = fmod(t, 9.0);
    unsigned sh = (unsigned)(t / 9.0) * 2246822519u;
    sh ^= sh >> 13;
    if (cycle < 0.7 && vis > 0.5) {
        double kk = cycle / 0.7;
        int sx = (int)((sh % 60) / 100.0 * W) + (int)(kk * W * 0.35);
        int sy = (int)(((sh >> 8) % 35) / 100.0 * H) +
                 (int)(kk * H * 0.16);
        double fade = sin(kk * 3.14159) * vis;
        for (int j = 0; j < 26; j++) {
            double a = fade * (1.0 - j / 26.0);
            SDL_Color c = {(Uint8)(30 + a * 200), (Uint8)(30 + a * 200),
                           (Uint8)(40 + a * 215), 255};
            fill_rect(sx - j * 3, sy - (int)(j * 1.4), 3, 2, c);
        }
    }
}

/* live conditions: clouds, rain, snow, fog, thunder flash */
static void draw_weather(int W, int H) {
    if (wx_code < 0) return;
    double t = now_sec();
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    /* clouds by cover % */
    int ncloud = wx_cloud * 14 / 100;
    for (int i = 0; i < ncloud; i++) {
        unsigned h = (unsigned)i * 2246822519u + 3266489917u;
        h ^= h >> 13;
        int cw = W / 5 + (int)(h % (W / 4));
        int chh = cw / 5;
        int cx = (int)(((h >> 8) % (W + cw)) +
                       (int)(t * (4 + (h >> 20) % 7))) % (W + cw) - cw;
        int cy = (int)((h >> 16) % (H / 3));
        Uint8 a = (Uint8)(26 + wx_cloud / 2);
        SDL_Color c = {200, 208, 224, a};
        if (sky_darkness > 0.6) { c.r = 90; c.g = 98; c.b = 120; }
        /* soft ellipse: stacked rows, alpha falls off at edges */
        for (int e = 0; e < 9; e++) {
            double v = (e - 4) / 4.0;
            int ew = (int)(cw * sqrt(1.0 - v * v * 0.82));
            int ex = cx + (cw - ew) / 2;
            int ey = cy + e * chh / 4;
            Uint8 ea = (Uint8)(c.a * (1.0 - v * v * 0.55));
            SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, ea);
            SDL_Rect r = {ex, ey, ew, chh / 4 + 1};
            SDL_RenderFillRect(ren, &r);
        }
    }
    int rain = (wx_code >= 51 && wx_code <= 67) ||
               (wx_code >= 80 && wx_code <= 82) || wx_code >= 95;
    int snow = (wx_code >= 71 && wx_code <= 77) ||
               wx_code == 85 || wx_code == 86;
    int fog = wx_code == 45 || wx_code == 48;
    if (rain) {
        int heavy = wx_code == 65 || wx_code == 82 || wx_code >= 95;
        int n = heavy ? 260 : 140;
        SDL_SetRenderDrawColor(ren, 170, 195, 230, 120);
        for (int i = 0; i < n; i++) {
            unsigned h = (unsigned)i * 2654435761u;
            h ^= h >> 15;
            int x = (int)((h % W) + (int)(t * 130)) % W;
            int y = (int)(((h >> 8) % H) + (int)(t * 620)) % H;
            SDL_RenderDrawLine(ren, x, y, x - 3, y + 16);
        }
    }
    if (snow) {
        int n = wx_code == 75 || wx_code == 86 ? 220 : 130;
        SDL_SetRenderDrawColor(ren, 240, 244, 252, 200);
        for (int i = 0; i < n; i++) {
            unsigned h = (unsigned)i * 3266489917u;
            h ^= h >> 13;
            double sway = sin(t * (0.6 + ((h >> 20) % 10) / 12.0) +
                              ((h >> 24) % 628) / 100.0) * 22;
            int x = (int)(((h % W) + (int)sway) % W + W) % W;
            int y = (int)(((h >> 8) % H) +
                          (int)(t * (26 + (h >> 16) % 30))) % H;
            int sz = 2 + (int)((h >> 28) % 3);
            SDL_Rect r = {x, y, sz, sz};
            SDL_RenderFillRect(ren, &r);
        }
    }
    if (fog) {
        for (int b = 0; b < 6; b++) {
            int y = H * (2 + b) / 9 + (int)(sin(t * 0.11 + b) * 14);
            SDL_SetRenderDrawColor(ren, 190, 198, 210, 34);
            SDL_Rect r = {0, y, W, H / 9};
            SDL_RenderFillRect(ren, &r);
        }
    }
    if (wx_code >= 95) { /* thunder: brief double flash, rare */
        double cyc = fmod(t, 11.0);
        unsigned h = (unsigned)(t / 11.0) * 668265263u;
        h ^= h >> 13;
        if ((h % 3) == 0 && cyc < 0.22) {
            double a = (cyc < 0.07 || (cyc > 0.12 && cyc < 0.19))
                           ? 52 : 10;
            SDL_SetRenderDrawColor(ren, 220, 228, 255, (Uint8)a);
            SDL_Rect r = {0, 0, W, H};
            SDL_RenderFillRect(ren, &r);
        }
    }
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
}


/* ambient screen (Xbox guide button): clock, weather, random quote
 * over the living sky. Quotes are public-domain lines, rotated
 * every 45 seconds. */
static const char *QUOTES[][2] = {
    {"The unexamined life is not worth living.", "Socrates"},
    {"We are what we repeatedly do. Excellence, then, is not an act, "
     "but a habit.", "Aristotle"},
    {"No man is an island entire of itself.", "John Donne"},
    {"Whatever you are, be a good one.", "Abraham Lincoln"},
    {"The best way to predict the future is to invent it.",
     "Alan Kay"},
    {"Simplicity is the ultimate sophistication.",
     "Leonardo da Vinci"},
    {"What we achieve inwardly will change outer reality.",
     "Plutarch"},
    {"He who has a why to live can bear almost any how.",
     "Friedrich Nietzsche"},
    {"The impediment to action advances action. What stands in the "
     "way becomes the way.", "Marcus Aurelius"},
    {"Knowing yourself is the beginning of all wisdom.",
     "Aristotle"},
    {"It is not the strongest of the species that survives, nor the "
     "most intelligent, but the one most responsive to change.",
     "Charles Darwin"},
    {"A journey of a thousand miles begins with a single step.",
     "Laozi"},
    {"The only true wisdom is in knowing you know nothing.",
     "Socrates"},
    {"Time is a game played beautifully by children.",
     "Heraclitus"},
    {"Music is the shorthand of emotion.", "Leo Tolstoy"},
    {"Where words fail, music speaks.",
     "Hans Christian Andersen"},
    {"The night is darkest just before the dawn.",
     "Thomas Fuller"},
    {"Stars, hide your fires; let not light see my black and deep "
     "desires.", "William Shakespeare"},
    {"We are all in the gutter, but some of us are looking at the "
     "stars.", "Oscar Wilde"},
    {"Two things are infinite: the universe and human stupidity.",
     "Albert Einstein"},
    {"Imagination is more important than knowledge.",
     "Albert Einstein"},
    {"The future depends on what you do today.",
     "Mahatma Gandhi"},
    {"Whether you think you can or you think you cannot, you are "
     "right.", "Henry Ford"},
    {"I have not failed. I have just found 10,000 ways that will "
     "not work.", "Thomas Edison"},
    {"The only way to do great work is to love what you do.",
     "Steve Jobs"},
    {"Play is the highest form of research.", "Albert Einstein"},
    {"Games are the most elevated form of investigation.",
     "Albert Einstein"},
    {"To play is to yield oneself to a kind of magic.",
     "Hugo Rahner"},
    {"Man only plays when he is in the fullest sense of the word a "
     "human being, and he is only fully a human being when he "
     "plays.", "Friedrich Schiller"},
    {"The opposite of play is not work. The opposite of play is "
     "depression.", "Brian Sutton-Smith"},
};
#define NQUOTES (sizeof QUOTES / sizeof *QUOTES)

static Font font_clock;

static void draw_ambient(const Config *cfg, UI *ui, int W, int H) {
    (void)cfg;
    float a = ui->ambient_anim;
    if (a <= 0.01f) return;
    float scale = H / 1080.0f;
    if (scale < 0.5f) scale = 0.5f;
    /* dim the library behind */
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, 6, 8, 16, (Uint8)(170 * a));
    SDL_Rect full = {0, 0, W, H};
    SDL_RenderFillRect(ren, &full);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);

    int rise = (int)((1.0f - a) * 36 * scale);
    time_t tt = time(NULL);
    struct tm tmv;
    localtime_r(&tt, &tmv);
    char clock_s[16], date_s[64];
    strftime(clock_s, sizeof clock_s, "%I:%M", &tmv);
    if (clock_s[0] == '0') memmove(clock_s, clock_s + 1, strlen(clock_s));
    strftime(date_s, sizeof date_s, "%A, %B %d", &tmv);
    int cy = H / 2 - (int)(240 * scale) + rise;
    int cw = text_width(&font_clock, clock_s);
    draw_text(&font_clock, clock_s, (W - cw) / 2, cy, COL_TEXT);
    int dw = text_width(&font_meta, date_s);
    draw_text(&font_meta, date_s, (W - dw) / 2,
              cy + (int)(190 * scale), COL_MUTED);

    int wy = cy + (int)(260 * scale);
    if (wx_code >= 0) {
        char wx[160];
        if (wx_temp > -900)
            snprintf(wx, sizeof wx, "%s  |  %.0f C  |  cloud %d%%",
                     wx_condition(), wx_temp, wx_cloud);
        else
            snprintf(wx, sizeof wx, "%s  |  cloud %d%%",
                     wx_condition(), wx_cloud);
        int ww = text_width(&font_tab, wx);
        draw_text(&font_tab, wx, (W - ww) / 2, wy, COL_TEXT);
    }

    /* quote, rotated every 45 s, wrapped and centred */
    unsigned qi = (unsigned)(tt / 45) % NQUOTES;
    const char *q = QUOTES[qi][0];
    int max_w = W * 3 / 5;
    int qy = wy + (int)(110 * scale);
    const char *p = q;
    while (*p) {
        char buf[512];
        size_t n = 0;
        const char *last_space = NULL;
        size_t last_n = 0;
        while (p[n] && n < sizeof buf - 1) {
            buf[n] = p[n];
            buf[n + 1] = 0;
            if (p[n] == ' ') { last_space = p + n; last_n = n; }
            if (text_width(&font_meta, buf) > max_w) break;
            n++;
        }
        if (p[n] && last_space && last_n > 0) {
            buf[last_n] = 0;
            p = last_space + 1;
        } else {
            p += n;
            while (*p == ' ') p++;
        }
        int lw = text_width(&font_meta, buf);
        draw_text(&font_meta, buf, (W - lw) / 2, qy, COL_TEXT);
        qy += (int)(40 * scale);
    }
    char attr[128];
    snprintf(attr, sizeof attr, "- %s", QUOTES[qi][1]);
    int aw = text_width(&font_hint, attr);
    draw_text(&font_hint, attr, (W - aw) / 2, qy + (int)(8 * scale),
              COL_ACCENT);
}

static void draw_frame(const Config *cfg, UI *ui, int W, int H) {
    draw_sky(cfg, W, H);
    if (cfg->stars) draw_stars(W, H);
    if (cfg->weather) draw_weather(W, H);
    float scale = H / 1080.0f;
    if (scale < 0.5f) scale = 0.5f;
    int margin = (int)(64 * scale);
    int header_h = (int)(110 * scale);
    int footer_h = (int)(64 * scale);

    /* header: category rail */
    int x = margin;
    for (int i = 0; i < nrail; i++) {
        SDL_Color col = i == ui->cat ? COL_ACCENT : COL_MUTED;
        int w = draw_text(&font_tab, rail[i], x, (int)(36 * scale), col);
        if (i == ui->cat)
            fill_rect(x, (int)(36 * scale) + font_tab.size + 6, w, 3,
                      COL_ACCENT);
        x += w + (int)(36 * scale);
        if (x > W - margin) break;
    }
    if (ui->search[0]) {
        char buf[96];
        snprintf(buf, sizeof buf, "Search: %s", ui->search);
        int w = text_width(&font_tab, buf);
        draw_text(&font_tab, buf, W - margin - w, (int)(36 * scale),
                  COL_TEXT);
    }

    /* grid geometry (Radio reserves a genre sidebar on the left) */
    int tile_w = (int)(cfg->tile_w * scale);
    int tile_h = tile_w * 4 / 3;
    int gap = (int)(28 * scale);
    int label_h = (int)(30 * scale);
    int sidebar_w = in_radio(ui) ? (int)(300 * scale) : 0;
    int grid_x = margin + sidebar_w;
    int cols = (W - grid_x - margin + gap) / (tile_w + gap);
    if (cols < 1) cols = 1;
    int grid_y = header_h;
    int have_card = ui->nview > 0 &&
                    games[ui->view[ui->focus]].card_extract;
    int bottom_h = footer_h + (int)((have_card ? 252 : 150) * scale);
    int grid_h = H - header_h - bottom_h;
    int row_h = tile_h + label_h + gap;

    /* scroll to keep focus visible */
    int focus_row = cols ? ui->focus / cols : 0;
    float target = focus_row * row_h - row_h;
    if (target < 0) target = 0;
    int rows = (ui->nview + cols - 1) / cols;
    float max_scroll = rows * row_h - grid_h;
    if (max_scroll < 0) max_scroll = 0;
    if (target > max_scroll) target = max_scroll;
    ui->scroll += (target - ui->scroll) * 0.22f;
    if (fabsf(target - ui->scroll) < 0.5f) ui->scroll = target;
    ui->focus_anim += (1.0f - ui->focus_anim) * 0.25f;
    if (ui->focus_anim > 0.99f) ui->focus_anim = 1.0f;

    if (ui->nview == 0) {
        draw_text(&font_title, "Nothing here yet", grid_x, grid_y + 40,
                  COL_MUTED);
    }

    /* genre sidebar */
    if (sidebar_w) {
        int sx = margin, sy = grid_y;
        fill_rect(sx - (int)(16 * scale), sy, sidebar_w - (int)(24 * scale),
                  grid_h, COL_PANEL);
        int row = (int)(46 * scale);
        for (int i = 0; i <= nradio_genres; i++) {
            const char *name = i == 0 ? "All Stations"
                                      : radio_genres[i - 1];
            int ry = sy + (int)(18 * scale) + i * row;
            if (ry + row > grid_y + grid_h) break;
            int selected = ui->radio_group == i;
            if (selected)
                fill_rect(sx - (int)(16 * scale), ry - (int)(6 * scale), 4,
                          row - (int)(8 * scale), COL_ACCENT);
            if (selected && ui->sidebar_focus)
                stroke_rect(sx - (int)(8 * scale), ry - (int)(8 * scale),
                            sidebar_w - (int)(40 * scale),
                            row - (int)(4 * scale), COL_ACCENT, 2);
            SDL_Rect clip = {sx, ry, sidebar_w - (int)(48 * scale), row};
            SDL_RenderSetClipRect(ren, &clip);
            draw_text(&font_tab, name, sx + (int)(12 * scale), ry,
                      selected ? COL_TEXT : COL_MUTED);
            SDL_RenderSetClipRect(ren, NULL);
        }
    }

    {
        SDL_Rect grid_clip = {grid_x - gap, grid_y, W - grid_x + gap,
                              grid_h};
        SDL_RenderSetClipRect(ren, &grid_clip);
    }
    for (int i = 0; i < ui->nview; i++) {
        int col = i % cols, row = i / cols;
        int tx = grid_x + col * (tile_w + gap);
        int ty = grid_y + row * row_h - (int)ui->scroll;
        if (ty + tile_h + label_h < grid_y || ty > grid_y + grid_h) continue;
        Game *g = &games[ui->view[i]];
        int focused = i == ui->focus;
        float pop = focused ? 1.0f + 0.05f * ui->focus_anim : 1.0f;
        int dw = (int)(tile_w * pop), dh = (int)(tile_h * pop);
        SDL_Rect r = {tx - (dw - tile_w) / 2, ty - (dh - tile_h) / 2, dw, dh};
        SDL_Texture *tex = cover_texture(g, tile_w);
        if (tex) {
            int tw, th;
            SDL_QueryTexture(tex, NULL, NULL, &tw, &th);
            /* cover-crop into tile */
            float src_ar = (float)tw / th, dst_ar = (float)dw / dh;
            SDL_Rect src = {0, 0, tw, th};
            if (src_ar > dst_ar) {
                src.w = (int)(th * dst_ar);
                src.x = (tw - src.w) / 2;
            } else {
                src.h = (int)(tw / dst_ar);
                src.y = (th - src.h) / 2;
            }
            SDL_RenderCopy(ren, tex, &src, &r);
        } else if (g->is_radio) {
            int gi = ui->view[i];
            draw_radio_tile(g, r, gi == radio_idx, radio_paused);
        } else {
            draw_placeholder(g, r);
        }
        if (focused)
            stroke_rect(r.x - 3, r.y - 3, r.w + 6, r.h + 6,
                        ui->sidebar_focus ? COL_MUTED : COL_ACCENT, 3);
        if (g->favorite)
            fill_rect(tx + tile_w - 18, ty + 8, 10, 10, COL_ACCENT);
        /* label, clipped to tile width */
        {
            SDL_Rect clip = {tx, ty + tile_h + 4, tile_w, label_h};
            SDL_RenderSetClipRect(ren, &clip);
            draw_text(&font_label, g->name, tx, ty + tile_h + 6,
                      focused ? COL_TEXT : COL_MUTED);
            SDL_Rect grid_clip = {grid_x - gap, grid_y,
                                  W - grid_x + gap, grid_h};
            SDL_RenderSetClipRect(ren, &grid_clip);
        }
    }

    SDL_RenderSetClipRect(ren, NULL);

    /* opaque bottom band so meta/status/hints never sit on coverart */
    fill_rect(0, H - bottom_h, W, bottom_h, COL_BG);
    fill_rect(0, H - bottom_h, W, 1, COL_PANEL);

    /* focused game meta */
    if (ui->nview > 0) {
        Game *g = &games[ui->view[ui->focus]];
        int meta_y = H - bottom_h + (int)(14 * scale);
        draw_text(&font_title, g->name, margin, meta_y, COL_TEXT);
        char meta[512] = "";
        if (g->platform && *g->platform && !g->is_radio) {
            strncat(meta, g->platform, sizeof meta - strlen(meta) - 1);
        }
        if (g->year > 0) {
            char tmp[32];
            snprintf(tmp, sizeof tmp, "%s%d", meta[0] ? "  ·  " : "", g->year);
            strncat(meta, tmp, sizeof meta - strlen(meta) - 1);
        }
        if (g->runner && *g->runner && !g->is_retroarch && !g->is_radio) {
            char tmp[128];
            snprintf(tmp, sizeof tmp, "%s%s runner", meta[0] ? "  ·  " : "",
                     g->runner);
            strncat(meta, tmp, sizeof meta - strlen(meta) - 1);
        }
        if (g->is_radio) {
            char tmp[600];
            snprintf(tmp, sizeof tmp, "Radio: %s  |  %s",
                     g->radio_group, g->radio_url);
            strncat(meta, tmp, sizeof meta - strlen(meta) - 1);
        }
        if (g->playtime_h >= 0.05) {
            char tmp[64];
            snprintf(tmp, sizeof tmp, "  ·  %.1f h played", g->playtime_h);
            strncat(meta, tmp, sizeof meta - strlen(meta) - 1);
        }
        if (g->card_genre) {
            char tmp[300];
            snprintf(tmp, sizeof tmp, "%s%s", meta[0] ? "  |  " : "",
                     g->card_genre);
            strncat(meta, tmp, sizeof meta - strlen(meta) - 1);
        }
        if (g->card_developer) {
            char tmp[200];
            snprintf(tmp, sizeof tmp, "  |  %s", g->card_developer);
            strncat(meta, tmp, sizeof meta - strlen(meta) - 1);
        }
        {
            SDL_Rect clip = {margin, meta_y + (int)(52 * scale),
                             W - 2 * margin, (int)(34 * scale)};
            SDL_RenderSetClipRect(ren, &clip);
            draw_text(&font_meta, meta, margin,
                      meta_y + (int)(52 * scale), COL_MUTED);
            SDL_RenderSetClipRect(ren, NULL);
        }
        if (g->card_extract) {
            /* word-wrap extract to 3 lines */
            int max_w = W - 2 * margin;
            int ly = meta_y + (int)(96 * scale);
            const char *p = g->card_extract;
            for (int line = 0; line < 3 && *p; line++) {
                char buf[512];
                size_t n = 0;
                const char *last_space = NULL;
                size_t last_n = 0;
                while (p[n] && n < sizeof buf - 1) {
                    buf[n] = p[n];
                    buf[n + 1] = 0;
                    if (p[n] == ' ') {
                        last_space = p + n;
                        last_n = n;
                    }
                    if (text_width(&font_hint, buf) > max_w) break;
                    n++;
                }
                if (p[n] && last_space && last_n > 0) {
                    buf[last_n] = 0;
                    p = last_space + 1;
                } else {
                    p += n;
                    while (*p == ' ') p++;
                }
                if (line == 2 && *p) {
                    size_t m = strlen(buf);
                    if (m > 3) strcpy(buf + m - 3, "...");
                }
                draw_text(&font_hint, buf, margin, ly, COL_TEXT);
                ly += (int)(30 * scale);
            }
        }
    }

    /* now playing bar */
    if (radio_idx >= 0 && radio_idx < ngames) {
        int bar_h = (int)(44 * scale);
        int bar_y = H - footer_h - bar_h;
        fill_rect(0, bar_y, W, bar_h, COL_PANEL);
        fill_rect(0, bar_y, W, 2, COL_ACCENT);
        char buf[768];
        snprintf(buf, sizeof buf, "%s  %s%s%s   Vol %d%%",
                 radio_paused ? "Paused:" : "Playing:",
                 games[radio_idx].name,
                 radio_title[0] ? "  -  " : "",
                 radio_title[0] ? radio_title : "", radio_volume);
        SDL_Rect clip = {margin, bar_y, W - 2 * margin, bar_h};
        SDL_RenderSetClipRect(ren, &clip);
        draw_text(&font_tab, buf, margin, bar_y + (int)(8 * scale),
                  COL_TEXT);
        SDL_RenderSetClipRect(ren, NULL);
    } else if (radio_status[0]) {
        draw_text(&font_hint, radio_status, margin,
                  H - footer_h - (int)(34 * scale), COL_ACCENT);
    }

    /* footer hints */
    {
        const char *cat = nrail ? rail[ui->cat] : "";
        int radio_view = !strcmp(cat, "Radio");
        draw_text(&font_hint,
                  radio_view || radio_idx >= 0
                      ? "A Play/Pause    B Stop/Back    LT/RT Volume    "
                        "Left Genres    LB/RB Category    X Favorite    "
                        "Y Search    Guide Ambient    Start Quit"
                      : "A Play    B Back    LB/RB Category    "
                        "X Favorite    Y Search    Guide Ambient    "
                        "Start Quit",
                  margin, H - footer_h + (int)(16 * scale), COL_MUTED);
    }

    draw_ambient(cfg, ui, W, H);

    /* on-screen keyboard */
    if (ui->searching) {
        int kw = (int)(72 * scale), kh = (int)(64 * scale);
        int panel_w = OSK_COLS * kw + 40, panel_h = OSK_ROWS_N * kh + 120;
        int px = (W - panel_w) / 2, py = (H - panel_h) / 2;
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
        SDL_Color dim = {0, 0, 0, 180};
        fill_rect(0, 0, W, H, dim);
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
        fill_rect(px, py, panel_w, panel_h, COL_PANEL);
        char buf[96];
        snprintf(buf, sizeof buf, "Search: %s_", ui->search);
        draw_text(&font_tab, buf, px + 20, py + 16, COL_TEXT);
        for (int r = 0; r < OSK_ROWS_N; r++)
            for (int col = 0; col < OSK_COLS; col++) {
                char ch = OSK_ROWS[r][col];
                if (!ch) continue;
                int kx = px + 20 + col * kw, ky = py + 80 + r * kh;
                if (col == ui->osk_x && r == ui->osk_y)
                    stroke_rect(kx, ky, kw - 8, kh - 8, COL_ACCENT, 3);
                char s[2] = {ch, 0};
                draw_text(&font_tab, s, kx + kw / 2 - 10, ky + 12, COL_TEXT);
            }
        draw_text(&font_hint, "A Type    X Backspace    B Done",
                  px + 20, py + panel_h - 36, COL_MUTED);
    }
    SDL_RenderPresent(ren);
}

/* ------------------------------------------------------------------ */
/* input                                                               */

static void ui_move(UI *ui, int dx, int dy, int cols) {
    if (ui->searching) {
        ui->osk_x += dx;
        ui->osk_y += dy;
        if (ui->osk_x < 0) ui->osk_x = OSK_COLS - 1;
        if (ui->osk_x >= OSK_COLS) ui->osk_x = 0;
        if (ui->osk_y < 0) ui->osk_y = OSK_ROWS_N - 1;
        if (ui->osk_y >= OSK_ROWS_N) ui->osk_y = 0;
        return;
    }
    if (in_radio(ui) && ui->sidebar_focus) {
        if (dx > 0) {
            ui->sidebar_focus = 0;
            return;
        }
        if (dy) {
            int n = nradio_genres + 1;
            ui->radio_group = (ui->radio_group + dy + n) % n;
            ui->focus = 0;
            ui->scroll = 0;
            rebuild_view(ui);
        }
        return;
    }
    if (in_radio(ui) && dx < 0 && ui->nview &&
        ui->focus % cols == 0) {
        ui->sidebar_focus = 1;
        return;
    }
    if (ui->nview == 0) return;
    int f = ui->focus + dx + dy * cols;
    if (dx && (f / cols) != (ui->focus / cols)) return; /* no row wrap */
    if (f < 0) f = 0;
    if (f >= ui->nview) f = ui->nview - 1;
    if (f != ui->focus) {
        ui->focus = f;
        ui->focus_anim = 0;
    }
}

static void ui_category(UI *ui, int dir) {
    ui->cat = (ui->cat + dir + nrail) % nrail;
    ui->sidebar_focus = 0;
    ui->focus = 0;
    ui->scroll = 0;
    ui->focus_anim = 0;
    rebuild_view(ui);
}


/* ------------------------------------------------------------------ */
/* onboarding / setup screen                                           */

static const char *g_screenshot = NULL;

static int config_file_exists(void) {
    char path[1024];
    snprintf(path, sizeof path, "%s/.config/divan/config.ini", home_dir());
    return file_exists(path);
}

static void config_save(const Config *c) {
    char dir[1024], path[1024];
    snprintf(dir, sizeof dir, "%s/.config/divan", home_dir());
    char cmd[1100];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir);
    if (system(cmd) != 0) {}
    snprintf(path, sizeof path, "%s/config.ini", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
            "# divan config\n"
            "lutris_data=%s\n"
            "lutris_config=%s\n"
            "retroarch_dir=%s\n"
            "retroarch_bin=%s\n"
            "lutris_bin=%s\n"
            "radio_playlist=%s\n"
            "mpv_bin=%s\n"
            "fullscreen=%d\n"
            "tile_w=%d\n"
            "stars=%d\n"
            "sky_realtime=%d\n"
            "weather=%d\n"
            "cards=%d\n",
            c->lutris_data, c->lutris_config, c->retroarch_dir,
            c->retroarch_bin, c->lutris_bin,
            c->radio_playlist ? c->radio_playlist : "", c->mpv_bin,
            c->fullscreen, c->tile_w, c->stars, c->sky_realtime,
            c->weather, c->cards);
    if (c->weather_lat) fprintf(f, "weather_lat=%s\n", c->weather_lat);
    if (c->weather_lon) fprintf(f, "weather_lon=%s\n", c->weather_lon);
    fclose(f);
}

/* fill in flatpak/snap locations when the defaults don't exist */
static void detect_paths(Config *c) {
    struct { char **dst; const char *probe; const char *alts[3]; } checks[] = {
        {&c->lutris_data, "pga.db",
         {".var/app/net.lutris.Lutris/data/lutris",
          "snap/lutris/current/.local/share/lutris", NULL}},
        {&c->lutris_config, "games",
         {".var/app/net.lutris.Lutris/config/lutris",
          "snap/lutris/current/.config/lutris", NULL}},
        {&c->retroarch_dir, "playlists",
         {".var/app/org.libretro.RetroArch/config/retroarch",
          "snap/retroarch/current/.config/retroarch", NULL}},
    };
    for (size_t i = 0; i < 3; i++) {
        char *probe = path_join(*checks[i].dst, checks[i].probe);
        struct stat st;
        int ok = stat(probe, &st) == 0;
        free(probe);
        if (ok) continue;
        for (int a = 0; checks[i].alts[a]; a++) {
            char *cand = path_join(home_dir(), checks[i].alts[a]);
            char *p2 = path_join(cand, checks[i].probe);
            if (stat(p2, &st) == 0) {
                free(*checks[i].dst);
                *checks[i].dst = cand;
                free(p2);
                break;
            }
            free(cand);
            free(p2);
        }
    }
}

static int bin_found(const char *name) {
    if (strchr(name, '/')) return access(name, X_OK) == 0;
    const char *path = getenv("PATH");
    if (!path) return 0;
    char *copy = xstrdup(path);
    int found = 0;
    for (char *tok = strtok(copy, ":"); tok && !found; tok = strtok(NULL, ":")) {
        char *cand = path_join(tok, name);
        found = access(cand, X_OK) == 0;
        free(cand);
    }
    free(copy);
    return found;
}

typedef struct {
    const char *label;
    const char *hint;
    char **value;
    int *toggle; /* kind 5 */
    int kind; /* 0 lutris data, 1 lutris config, 2 retroarch dir,
                 3 binary, 4 optional file, 5 on/off toggle */
} SetupField;

static int field_status(const SetupField *f) {
    if (f->kind == 5) return *f->toggle;
    struct stat st;
    char *probe = NULL;
    switch (f->kind) {
    case 0: probe = path_join(*f->value, "pga.db"); break;
    case 1: probe = path_join(*f->value, "games"); break;
    case 2: probe = path_join(*f->value, "playlists"); break;
    case 4: {
        if (!*f->value || !**f->value) return 1; /* auto-discover */
        char *full = expand_home(*f->value);
        int ok = file_exists(full);
        free(full);
        return ok;
    }
    default: return bin_found(*f->value);
    }
    int ok = stat(probe, &st) == 0;
    free(probe);
    return ok;
}

static const char *PATH_OSK_ROWS[] = {
    "1234567890-._",
    "qwertyuiop/~",
    "asdfghjkl",
    "zxcvbnm ",
};
#define PATH_OSK_COLS 13
#define PATH_OSK_ROWS_N 4

/* returns 1 if saved, 0 if skipped */
static int run_onboarding(Config *cfg, SDL_Window *win,
                          SDL_GameController **pad) {
    detect_paths(cfg);
    weather_poll(cfg, cfg->weather);
    SetupField fields[] = {
        {"Lutris data directory", "contains pga.db and coverart/",
         &cfg->lutris_data, NULL, 0},
        {"Lutris config directory", "contains games/*.yml",
         &cfg->lutris_config, NULL, 1},
        {"RetroArch directory", "contains playlists/content_history.lpl",
         &cfg->retroarch_dir, NULL, 2},
        {"RetroArch binary", "used to launch history entries",
         &cfg->retroarch_bin, NULL, 3},
        {"Lutris binary", "used for wine and other non-linux runners",
         &cfg->lutris_bin, NULL, 3},
        {"Radio playlist (.m3u)",
         "internet radio stations; empty = auto-discover",
         &cfg->radio_playlist, NULL, 4},
        {"mpv binary", "radio playback backend", &cfg->mpv_bin, NULL, 3},
        {"Night sky animation", "twinkling stars and shooting stars",
         NULL, &cfg->stars, 5},
        {"Sky follows time of day",
         "dawn, day, dusk and night colours from the local clock",
         NULL, &cfg->sky_realtime, 5},
        {"Sky follows weather",
         "live clouds, rain, snow and fog (Open-Meteo, IP location)",
         NULL, &cfg->weather, 5},
        {"Game data cards",
         "Wikipedia/Wikidata summary, genre and developer per game",
         NULL, &cfg->cards, 5},
    };
    const int nfields = 11;
    int focus = 0, editing = 0, osk_x = 0, osk_y = 0, upper = 0;
    char buf[1024] = "";
    int frames = 0;
    SDL_StartTextInput();
    for (;;) {
        int W, H;
        SDL_GetWindowSize(win, &W, &H);
        float scale = H / 1080.0f;
        if (scale < 0.5f) scale = 0.5f;
        int margin = (int)(96 * scale);

        SDL_Event ev;
        int got = SDL_WaitEventTimeout(&ev, 250);
        if (got) {
            do {
                if (ev.type == SDL_QUIT) { SDL_StopTextInput(); return 0; }
                if (ev.type == SDL_CONTROLLERDEVICEADDED && !*pad)
                    *pad = SDL_GameControllerOpen(ev.cdevice.which);
                int dx = 0, dy = 0, act_a = 0, act_b = 0, act_x = 0,
                    act_y = 0, act_start = 0;
                if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                    Uint8 b = ev.cbutton.button;
                    if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT) dx = -1;
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) dx = 1;
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) dy = -1;
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) dy = 1;
                    else if (b == SDL_CONTROLLER_BUTTON_A) act_a = 1;
                    else if (b == SDL_CONTROLLER_BUTTON_B) act_b = 1;
                    else if (b == SDL_CONTROLLER_BUTTON_X) act_x = 1;
                    else if (b == SDL_CONTROLLER_BUTTON_Y) act_y = 1;
                    else if (b == SDL_CONTROLLER_BUTTON_START) act_start = 1;
                } else if (ev.type == SDL_KEYDOWN) {
                    SDL_Keycode k = ev.key.keysym.sym;
                    if (k == SDLK_LEFT) dx = -1;
                    else if (k == SDLK_RIGHT) dx = 1;
                    else if (k == SDLK_UP) dy = -1;
                    else if (k == SDLK_DOWN) dy = 1;
                    else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) act_a = 1;
                    else if (k == SDLK_ESCAPE) act_b = 1;
                    else if (k == SDLK_BACKSPACE) act_x = 1;
                    else if (k == SDLK_TAB && !editing) dy = 1;
                } else if (ev.type == SDL_TEXTINPUT && editing) {
                    size_t n = strlen(buf);
                    if (n + strlen(ev.text.text) < sizeof buf)
                        strcat(buf, ev.text.text);
                }
                if (editing) {
                    osk_x = (osk_x + dx + PATH_OSK_COLS) % PATH_OSK_COLS;
                    osk_y = (osk_y + dy + PATH_OSK_ROWS_N) % PATH_OSK_ROWS_N;
                    if (act_a) {
                        char ch = PATH_OSK_ROWS[osk_y][osk_x];
                        if (ch) {
                            if (upper) ch = (char)toupper((unsigned char)ch);
                            size_t n = strlen(buf);
                            if (n + 1 < sizeof buf) {
                                buf[n] = ch;
                                buf[n + 1] = 0;
                            }
                        }
                    } else if (act_x) {
                        size_t n = strlen(buf);
                        if (n) buf[n - 1] = 0;
                    } else if (act_y) {
                        upper = !upper;
                    } else if (act_b || act_start) {
                        free(*fields[focus].value);
                        *fields[focus].value = xstrdup(buf);
                        editing = 0;
                    }
                } else {
                    focus = (focus + dy + nfields) % nfields;
                    if (fields[focus].kind == 5 &&
                        (act_a || dx)) {
                        *fields[focus].toggle =
                            !*fields[focus].toggle;
                    } else if (act_a) {
                        snprintf(buf, sizeof buf, "%s",
                                 *fields[focus].value
                                     ? *fields[focus].value : "");
                        editing = 1;
                        osk_x = osk_y = 0;
                    } else if (act_y || act_start) {
                        config_save(cfg);
                        SDL_StopTextInput();
                        return 1;
                    } else if (act_b) {
                        SDL_StopTextInput();
                        return 0;
                    }
                }
            } while (SDL_PollEvent(&ev));
        }

        /* draw */
        draw_sky(cfg, W, H);
        if (cfg->stars) draw_stars(W, H);
        if (cfg->weather) draw_weather(W, H);
        int y = (int)(72 * scale);
        draw_text(&font_title, "Welcome to divan", margin, y, COL_TEXT);
        y += (int)(64 * scale);
        draw_text(&font_meta,
                  "Point divan at your Lutris and RetroArch directories. "
                  "Detected paths are pre-filled.",
                  margin, y, COL_MUTED);
        y += (int)(72 * scale);
        int row_h = (int)(68 * scale);
        for (int i = 0; i < nfields; i++) {
            int ry = y + i * row_h;
            if (i == focus)
                stroke_rect(margin - 16, ry - 10, W - 2 * margin + 32,
                            row_h - 12, COL_ACCENT, 2);
            draw_text(&font_tab, fields[i].label, margin, ry, COL_TEXT);
            draw_text(&font_hint, fields[i].hint, margin,
                      ry + (int)(36 * scale), COL_MUTED);
            if (fields[i].kind == 5) {
                const char *onoff = *fields[i].toggle ? "on" : "off";
                draw_text(&font_meta, onoff, margin + (int)(520 * scale),
                          ry, *fields[i].toggle ? COL_ACCENT
                                                : COL_MUTED);
                continue;
            }
            const char *val = (editing && i == focus)
                                  ? buf
                                  : (*fields[i].value ? *fields[i].value
                                                      : "");
            char shown[1100];
            snprintf(shown, sizeof shown, "%s%s", val,
                     (editing && i == focus) ? "_" : "");
            /* keep the tail visible for long paths */
            int max_w = W - 2 * margin - (int)(220 * scale);
            const char *tail = shown;
            while (*tail && text_width(&font_meta, tail) > max_w) tail++;
            draw_text(&font_meta, tail, margin + (int)(520 * scale), ry,
                      i == focus ? COL_TEXT : COL_MUTED);
            int ok = field_status(&fields[i]);
            const char *status = ok ? "found" : "not found";
            int sw = text_width(&font_meta, status);
            draw_text(&font_meta, status, W - margin - sw, ry,
                      ok ? COL_ACCENT : COL_MUTED);
        }
        int foot_y = H - (int)(64 * scale);
        if (editing) {
            int kw = (int)(64 * scale), kh = (int)(56 * scale);
            int panel_w = PATH_OSK_COLS * kw + 40;
            int panel_h = PATH_OSK_ROWS_N * kh + 40;
            int px = (W - panel_w) / 2, py = foot_y - panel_h - 16;
            fill_rect(px, py, panel_w, panel_h, COL_PANEL);
            for (int r = 0; r < PATH_OSK_ROWS_N; r++)
                for (int col = 0; col < PATH_OSK_COLS; col++) {
                    char ch = PATH_OSK_ROWS[r][col];
                    if (!ch) continue;
                    int kx = px + 20 + col * kw, ky = py + 20 + r * kh;
                    if (col == osk_x && r == osk_y)
                        stroke_rect(kx, ky, kw - 8, kh - 8, COL_ACCENT, 3);
                    char s[2] = {upper ? (char)toupper((unsigned char)ch)
                                       : ch, 0};
                    draw_text(&font_tab, s, kx + kw / 2 - 10, ky + 10,
                              COL_TEXT);
                }
            draw_text(&font_hint,
                      "A Type    X Backspace    Y Case    B Done",
                      margin, foot_y, COL_MUTED);
        } else {
            draw_text(&font_hint,
                      "D-pad Select    A Edit/Toggle    "
                      "Y Save & continue    B Skip for now",
                      margin, foot_y, COL_MUTED);
        }
        SDL_RenderPresent(ren);
        frames++;
        if (g_screenshot && frames >= 2) {
            SDL_Surface *shot = SDL_CreateRGBSurfaceWithFormat(
                0, W, H, 32, SDL_PIXELFORMAT_RGBA32);
            if (shot) {
                if (SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_RGBA32,
                                         shot->pixels, shot->pitch) == 0)
                    SDL_SaveBMP(shot, g_screenshot);
                SDL_FreeSurface(shot);
            }
            SDL_StopTextInput();
            return 0;
        }
    }
}

/* ------------------------------------------------------------------ */
/* main                                                                */

static const char *find_font(const Config *c) {
    static const char *candidates[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        NULL,
    };
    if (c->font_path && file_exists(c->font_path)) return c->font_path;
    const char *env = getenv("DIVAN_FONT");
    if (env && file_exists(env)) return env;
    for (int i = 0; candidates[i]; i++)
        if (file_exists(candidates[i])) return candidates[i];
    return NULL;
}

int main(int argc, char **argv) {
    Config cfg;
    config_defaults(&cfg);
    config_load(&cfg);
    int smoke = 0, dump = 0, setup = 0, selftest_radio = 0;
    int ambient_start = 0;
    const char *start_category = NULL;
    const char *screenshot = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--windowed")) cfg.fullscreen = 0;
        else if (!strcmp(argv[i], "--fullscreen")) cfg.fullscreen = 1;
        else if (!strcmp(argv[i], "--smoke")) smoke = 3;
        else if (!strcmp(argv[i], "--dump")) dump = 1;
        else if (!strcmp(argv[i], "--setup")) setup = 1;
        else if (!strcmp(argv[i], "--ambient")) ambient_start = 1;
        else if (!strcmp(argv[i], "--screenshot") && i + 1 < argc) {
            screenshot = argv[++i];
            g_screenshot = screenshot;
        }
        else if (!strcmp(argv[i], "--lutris-data") && i + 1 < argc) {
            free(cfg.lutris_data);
            cfg.lutris_data = xstrdup(argv[++i]);
        } else if (!strcmp(argv[i], "--lutris-config") && i + 1 < argc) {
            free(cfg.lutris_config);
            cfg.lutris_config = xstrdup(argv[++i]);
        } else if (!strcmp(argv[i], "--retroarch-dir") && i + 1 < argc) {
            free(cfg.retroarch_dir);
            cfg.retroarch_dir = xstrdup(argv[++i]);
        } else if (!strcmp(argv[i], "--radio") && i + 1 < argc) {
            free(cfg.radio_playlist);
            cfg.radio_playlist = xstrdup(argv[++i]);
        } else if (!strcmp(argv[i], "--selftest-radio")) selftest_radio = 1;
        else if (!strcmp(argv[i], "--category") && i + 1 < argc) {
            start_category = argv[++i];
        } else if (!strcmp(argv[i], "--help")) {
            printf("divan — couch UI for Lutris + RetroArch + radio\n"
                   "  --windowed  --fullscreen  --smoke  --dump  --setup\n"
                   "  --screenshot FILE.bmp  --category NAME\n"
                   "  --lutris-data DIR  --lutris-config DIR\n"
                   "  --retroarch-dir DIR  --radio PLAYLIST.m3u\n"
                   "Config: ~/.config/divan/config.ini\n");
            return 0;
        }
    }

    if (selftest_radio) {
        int n = load_radio_playlist(&cfg);
        printf("radio stations: %d (playlist: %s)\n", n,
               g_radio_playlist_path ? g_radio_playlist_path : "none");
        if (!n) return 1;
        int gi = -1;
        for (int i = 0; i < ngames; i++)
            if (games[i].is_radio) { gi = i; break; }
        printf("playing: %s\n", games[gi].name);
        radio_play(&cfg, gi);
        if (mpv_pid <= 0) {
            printf("FAIL: %s\n", radio_status);
            return 1;
        }
        for (int i = 0; i < 30 && mpv_pid > 0; i++) {
            struct timespec ts = {0, 200000000};
            nanosleep(&ts, NULL);
            radio_poll();
        logos_poll(&cfg);
            if (radio_title[0]) break;
        }
        printf("status: %s  title: %s\n", radio_status,
               radio_title[0] ? radio_title : "(none yet)");
        radio_toggle_pause();
        printf("paused: %d\n", radio_paused);
        radio_set_volume(-10);
        printf("volume: %d\n", radio_volume);
        radio_stop();
        printf("stopped: pid=%ld idx=%d\n", (long)mpv_pid, radio_idx);
        logos_kick(&cfg);
        for (int i = 0; i < 50; i++) {
            int active = 0;
            for (int j = 0; j < nlogo_fetches; j++)
                if (logo_fetches[j].pid > 0) active++;
            if (!active) break;
            struct timespec ts = {0, 200000000};
            nanosleep(&ts, NULL);
            logos_poll(&cfg);
        }
        int logos = 0, remote = 0;
        for (int i = 0; i < ngames; i++)
            if (games[i].is_radio && games[i].radio_logo_url) {
                remote++;
                if (games[i].art_path) logos++;
            }
        printf("logos: %d/%d remote tvg-logos cached\n", logos, remote);
        return mpv_pid == -1 && radio_idx == -1 ? 0 : 1;
    }

    if (dump) {
        load_lutris(&cfg);
        load_retroarch_history(&cfg);
        load_radio_playlist(&cfg);
        build_rail();
        for (int i = 0; i < ngames; i++)
            printf("%s\t%s\t%s\t%s\t%s\n",
                   games[i].is_radio ? "radio"
                   : games[i].is_retroarch ? "retroarch" : "lutris",
                   games[i].name, games[i].platform ? games[i].platform : "",
                   games[i].art_path ? "art"
                   : games[i].is_radio ? "generated" : "no-art",
                   games[i].favorite ? "fav" : "-");
        if (g_radio_playlist_path)
            printf("radio playlist: %s\n", g_radio_playlist_path);
        printf("rail:");
        for (int i = 0; i < nrail; i++) printf(" %s |", rail[i]);
        printf("\n");
        return 0;
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        fprintf(stderr, "divan: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    const char *font = find_font(&cfg);
    if (!font) {
        fprintf(stderr, "divan: no font found (set DIVAN_FONT or font= in config)\n");
        return 1;
    }
    {
        FILE *ff = fopen(font, "rb");
        if (!ff) {
            fprintf(stderr, "divan: cannot open font %s\n", font);
            return 1;
        }
        fseek(ff, 0, SEEK_END);
        long fsize = ftell(ff);
        fseek(ff, 0, SEEK_SET);
        font_file = malloc(fsize);
        if (fread(font_file, 1, fsize, ff) != (size_t)fsize) {
            fprintf(stderr, "divan: cannot read font %s\n", font);
            return 1;
        }
        fclose(ff);
    }

    SDL_Window *win = SDL_CreateWindow(
        "divan", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1920, 1080,
        SDL_WINDOW_SHOWN | (cfg.fullscreen && !smoke && !screenshot
                                ? SDL_WINDOW_FULLSCREEN_DESKTOP
                                : SDL_WINDOW_RESIZABLE));
    if (!win) {
        fprintf(stderr, "divan: window failed: %s\n", SDL_GetError());
        return 1;
    }
    ren = SDL_CreateRenderer(win, -1,
                             SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) {
        fprintf(stderr, "divan: renderer failed: %s\n", SDL_GetError());
        return 1;
    }
    if (!font_load(&font_title, 40) || !font_load(&font_tab, 26) ||
        !font_load(&font_meta, 24) || !font_load(&font_label, 19) ||
        !font_load(&font_hint, 20) || !font_load(&font_clock, 150)) {
        fprintf(stderr, "divan: font atlas failed\n");
        return 1;
    }
    SDL_ShowCursor(SDL_DISABLE);

    SDL_GameController *pad = NULL;
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i)) {
            pad = SDL_GameControllerOpen(i);
            if (pad) break;
        }

    {
        char *probe = path_join(cfg.lutris_data, "pga.db");
        int have_db = file_exists(probe);
        free(probe);
        if (setup || (!smoke && (!config_file_exists() || !have_db)))
            run_onboarding(&cfg, win, &pad);
        if (g_screenshot && setup) return 0;
    }
    {
        int n_lutris = load_lutris(&cfg);
        int n_ra = load_retroarch_history(&cfg);
        int n_radio = load_radio_playlist(&cfg);
        logos_kick(&cfg);
        build_rail();
        fprintf(stderr,
                "divan: %d lutris games, %d retroarch history entries, "
                "%d radio stations\n",
                n_lutris, n_ra, n_radio);
    }

    UI ui;
    memset(&ui, 0, sizeof ui);
    if (ambient_start) { ui.ambient = 1; ui.ambient_anim = 1.0f; }
    ui.cat = 0;
    if (start_category)
        for (int i = 0; i < nrail; i++)
            if (!strcmp(rail[i], start_category)) ui.cat = i;
    rebuild_view(&ui);
    if (ui.nview == 0 && nrail > 3 && !start_category) {
        ui.cat = 3;
        rebuild_view(&ui);
    }

    int W = 1920, H = 1080;
    Uint32 last_stick = 0;
    int frames = 0;
    while (!ui.quit) {
        SDL_GetWindowSize(win, &W, &H);
        float scale = H / 1080.0f;
        if (scale < 0.5f) scale = 0.5f;
        int tile_w = (int)(cfg.tile_w * scale);
        int sidebar_w = in_radio(&ui) ? (int)(300 * scale) : 0;
        int cols = (W - 2 * (int)(64 * scale) - sidebar_w +
                    (int)(28 * scale)) /
                   (tile_w + (int)(28 * scale));
        if (cols < 1) cols = 1;

        int animating = ui.focus_anim < 1.0f;
        SDL_Event ev;
        int got = animating ? SDL_PollEvent(&ev)
                            : SDL_WaitEventTimeout(&ev,
                                                   cfg.stars ? 50 : 250);
        if (got) {
            do {
                switch (ev.type) {
                case SDL_QUIT:
                    ui.quit = 1;
                    break;
                case SDL_CONTROLLERDEVICEADDED:
                    if (!pad) pad = SDL_GameControllerOpen(ev.cdevice.which);
                    break;
                case SDL_CONTROLLERDEVICEREMOVED:
                    if (pad) { SDL_GameControllerClose(pad); pad = NULL; }
                    break;
                case SDL_CONTROLLERBUTTONDOWN: {
                    Uint8 b = ev.cbutton.button;
                    if (b == SDL_CONTROLLER_BUTTON_GUIDE)
                        ui.ambient = !ui.ambient;
                    else if (ui.ambient) {
                        if (b == SDL_CONTROLLER_BUTTON_A ||
                            b == SDL_CONTROLLER_BUTTON_B)
                            ui.ambient = 0;
                    }
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT) ui_move(&ui, -1, 0, cols);
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) ui_move(&ui, 1, 0, cols);
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) ui_move(&ui, 0, -1, cols);
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) ui_move(&ui, 0, 1, cols);
                    else if (b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) ui_category(&ui, -1);
                    else if (b == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) ui_category(&ui, 1);
                    else if (b == SDL_CONTROLLER_BUTTON_START) ui.quit = 1;
                    else if (b == SDL_CONTROLLER_BUTTON_BACK) {
                            run_onboarding(&cfg, win, &pad);
                            for (int i = 0; i < ngames; i++) {
                                if (games[i].tex)
                                    SDL_DestroyTexture(games[i].tex);
                            }
                            radio_stop();
                            cards_forget();
                            logos_forget();
                            ngames = 0;
                            nrail = 0;
                            load_lutris(&cfg);
                            load_retroarch_history(&cfg);
                            load_radio_playlist(&cfg);
                            logos_kick(&cfg);
                            build_rail();
                            ui.cat = 0;
                            ui.focus = 0;
                            ui.scroll = 0;
                            rebuild_view(&ui);
                    }
                    else if (b == SDL_CONTROLLER_BUTTON_Y) ui.searching = !ui.searching;
                    else if (b == SDL_CONTROLLER_BUTTON_X) {
                        if (ui.searching) {
                            size_t n = strlen(ui.search);
                            if (n) ui.search[n - 1] = 0;
                            rebuild_view(&ui);
                        } else if (ui.nview) {
                            Game *g = &games[ui.view[ui.focus]];
                            g->favorite = !g->favorite;
                            set_favorite(&cfg, g);
                            if (!strcmp(rail[ui.cat], "Favorites"))
                                rebuild_view(&ui);
                        }
                    } else if (b == SDL_CONTROLLER_BUTTON_B) {
                        if (ui.searching) ui.searching = 0;
                        else if (ui.sidebar_focus) ui.sidebar_focus = 0;
                        else if (radio_idx >= 0) {
                            radio_stop();
                            snprintf(radio_status, sizeof radio_status,
                                     "Radio stopped");
                        } else if (ui.search[0]) {
                            ui.search[0] = 0;
                            rebuild_view(&ui);
                        } else ui.quit = 1;
                    } else if (b == SDL_CONTROLLER_BUTTON_A) {
                        if (ui.sidebar_focus) ui.sidebar_focus = 0;
                        else if (ui.searching) {
                            char ch = OSK_ROWS[ui.osk_y][ui.osk_x];
                            size_t n = strlen(ui.search);
                            if (ch && n + 1 < sizeof ui.search) {
                                ui.search[n] = ch;
                                ui.search[n + 1] = 0;
                                ui.focus = 0;
                                rebuild_view(&ui);
                            }
                        } else if (ui.nview) {
                            int gi = ui.view[ui.focus];
                            if (games[gi].is_radio) {
                                if (gi == radio_idx) radio_toggle_pause();
                                else radio_play(&cfg, gi);
                            } else {
                                /* radio keeps playing into the game */
                                launch_game(&cfg, win, &pad, &games[gi]);
                            }
                        }
                    }
                    break;
                }
                case SDL_KEYDOWN: {
                    SDL_Keycode k = ev.key.keysym.sym;
                    if (k == SDLK_g && !ui.searching)
                        ui.ambient = !ui.ambient;
                    else if (ui.ambient) {
                        if (k == SDLK_ESCAPE || k == SDLK_RETURN)
                            ui.ambient = 0;
                    }
                    else if (k == SDLK_LEFT) ui_move(&ui, -1, 0, cols);
                    else if (k == SDLK_RIGHT) ui_move(&ui, 1, 0, cols);
                    else if (k == SDLK_UP) ui_move(&ui, 0, -1, cols);
                    else if (k == SDLK_DOWN) ui_move(&ui, 0, 1, cols);
                    else if (k == SDLK_TAB)
                        ui_category(&ui, (ev.key.keysym.mod & KMOD_SHIFT) ? -1 : 1);
                    else if (k == SDLK_F1) {
                        run_onboarding(&cfg, win, &pad);
                        for (int i = 0; i < ngames; i++)
                            if (games[i].tex)
                                SDL_DestroyTexture(games[i].tex);
                        radio_stop();
                        cards_forget();
                        logos_forget();
                        ngames = 0;
                        nrail = 0;
                        load_lutris(&cfg);
                        load_retroarch_history(&cfg);
                        load_radio_playlist(&cfg);
                        logos_kick(&cfg);
                        build_rail();
                        ui.cat = 0;
                        ui.focus = 0;
                        ui.scroll = 0;
                        rebuild_view(&ui);
                    }
                    else if (k == SDLK_q && !ui.searching) ui.quit = 1;
                    else if (k == SDLK_ESCAPE) {
                        if (ui.searching) ui.searching = 0;
                        else if (ui.sidebar_focus) ui.sidebar_focus = 0;
                        else if (radio_idx >= 0) {
                            radio_stop();
                            snprintf(radio_status, sizeof radio_status,
                                     "Radio stopped");
                        } else if (ui.search[0]) { ui.search[0] = 0; rebuild_view(&ui); }
                        else ui.quit = 1;
                    } else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) {
                        if (ui.sidebar_focus) ui.sidebar_focus = 0;
                        else if (!ui.searching && ui.nview) {
                            int gi = ui.view[ui.focus];
                            if (games[gi].is_radio) {
                                if (gi == radio_idx) radio_toggle_pause();
                                else radio_play(&cfg, gi);
                            } else {
                                /* radio keeps playing into the game */
                                launch_game(&cfg, win, &pad, &games[gi]);
                            }
                        }
                    } else if (k == SDLK_SPACE && !ui.searching) {
                        radio_toggle_pause();
                    } else if ((k == SDLK_PLUS || k == SDLK_EQUALS) &&
                               !ui.searching) {
                        radio_set_volume(5);
                    } else if (k == SDLK_MINUS && !ui.searching) {
                        radio_set_volume(-5);
                    } else if (k == SDLK_f && !ui.searching && ui.nview) {
                        Game *g = &games[ui.view[ui.focus]];
                        g->favorite = !g->favorite;
                        set_favorite(&cfg, g);
                    } else if (k == SDLK_SLASH || k == SDLK_s) {
                        if (!ui.searching) ui.searching = 1;
                    } else if (ui.searching && k == SDLK_BACKSPACE) {
                        size_t n = strlen(ui.search);
                        if (n) ui.search[n - 1] = 0;
                        rebuild_view(&ui);
                    } else if (ui.searching && k >= SDLK_a && k <= SDLK_z) {
                        size_t n = strlen(ui.search);
                        if (n + 1 < sizeof ui.search) {
                            ui.search[n] = (char)k;
                            ui.search[n + 1] = 0;
                            ui.focus = 0;
                            rebuild_view(&ui);
                        }
                    }
                    break;
                }
                }
            } while (SDL_PollEvent(&ev));
        }
        radio_poll();
        weather_poll(&cfg, cfg.weather || ui.ambient);
        cards_poll(&cfg);
        ui.ambient_anim += ((ui.ambient ? 1.0f : 0.0f) -
                            ui.ambient_anim) * 0.14f;
        if (fabsf((ui.ambient ? 1.0f : 0.0f) - ui.ambient_anim) < 0.01f)
            ui.ambient_anim = ui.ambient ? 1.0f : 0.0f;
        if (cards_dirty_rail) {
            cards_dirty_rail = 0;
            char cur[512] = "";
            if (nrail) snprintf(cur, sizeof cur, "%s", rail[ui.cat]);
            build_rail();
            for (int i = 0; i < nrail; i++)
                if (!strcmp(rail[i], cur)) ui.cat = i;
            if (ui.cat >= nrail) ui.cat = 0;
            rebuild_view(&ui);
        }
        /* LT/RT volume with repeat delay */
        if (pad) {
            static Uint32 last_trig = 0;
            Uint32 now = SDL_GetTicks();
            Sint16 lt = SDL_GameControllerGetAxis(
                pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
            Sint16 rt = SDL_GameControllerGetAxis(
                pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
            if (now - last_trig > 160 && (lt > 12000 || rt > 12000)) {
                radio_set_volume(rt > lt ? 5 : -5);
                last_trig = now;
            }
        }
        /* left stick with repeat delay (swallowed while ambient,
         * like the buttons; LT/RT volume stays live) */
        if (pad && !ui.ambient) {
            Uint32 now = SDL_GetTicks();
            Sint16 ax = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
            Sint16 ay = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
            if (now - last_stick > 180 && (abs(ax) > 16000 || abs(ay) > 16000)) {
                if (abs(ax) > abs(ay)) ui_move(&ui, ax > 0 ? 1 : -1, 0, cols);
                else ui_move(&ui, 0, ay > 0 ? 1 : -1, cols);
                last_stick = now;
            }
        }
        draw_frame(&cfg, &ui, W, H);
        frames++;
        if (screenshot && frames >= 2) {
            SDL_Surface *shot = SDL_CreateRGBSurfaceWithFormat(
                0, W, H, 32, SDL_PIXELFORMAT_RGBA32);
            if (shot) {
                /* re-render into backbuffer then read */
                draw_frame(&cfg, &ui, W, H);
                if (SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_RGBA32,
                                         shot->pixels, shot->pitch) == 0)
                    SDL_SaveBMP(shot, screenshot);
                SDL_FreeSurface(shot);
            }
            break;
        }
        if (smoke && frames >= smoke) break;
    }

    radio_stop();
    if (pad) SDL_GameControllerClose(pad);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
