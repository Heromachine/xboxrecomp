/**
 * Player-facing engine options ("mods") and the menu page that sets them.
 *
 * The values live here so any layer can read them. They start from the
 * environment (the launcher's settings and the debug switches of old) and are
 * then overridden by <save dir>\mods.ini, which the menu writes on every change.
 *
 * The page is drawn by the engine over the title's own menu, after the frame
 * reaches the back buffer. A title decides where it opens from: see
 * mods_options_state() in Breakdown's src/recomp_manual.c for the pattern. A
 * title that never calls d3d8_mods_list_seen() shows nothing.
 */
#ifndef D3D8_MODS_H
#define D3D8_MODS_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    D3D8_MOD_BLOOM,            /* percent of the title's glow; 100 is untouched */
    D3D8_MOD_FOG_INTENSITY,    /* percent of the title's fog mix; 0 turns fog off */
    D3D8_MOD_FOG_DISTANCE,     /* percent of the title's fog distances */
    D3D8_MOD_FOG_BRIGHTNESS,   /* percent of the way from the fog colour to white */
    D3D8_MOD_MIPMAPS,
    D3D8_MOD_ANISO,
    D3D8_MOD_BRIGHTNESS,
    D3D8_MOD_RESOLUTION,
    D3D8_MOD_FOV,              /* degrees; only a title that hooks it reacts */
    D3D8_MOD_WIDESCREEN,       /* use d3d8_mods_widescreen(), not the live value */
    D3D8_MOD_FAST_PICKUPS,     /* percent of normal speed; 100 is off; only a title that hooks it reacts */
    D3D8_MOD_BUTTON_LAYOUT,    /* 0 is the original; the title applies it to pad reads */
    D3D8_MOD_GOD_MODE,         /* the player's health never drops; only a title that hooks it reacts */
    D3D8_MOD_MOUSE_KEYBOARD,   /* the title's own keyboard and mouse scheme; only a title that hooks it reacts */
    D3D8_MOD_MOUSE_SENSITIVITY,/* 1-20, 10 is the middle */
    D3D8_MOD_INVERT_MOUSE,     /* mouse forward looks down */
    D3D8_MOD_SHADOW_QUALITY,   /* 0 low (the title's own shadow maps), 1 medium, 2 high: shadow maps
                                * drawn 2x or 4x larger. See SHADOW MAPS in nv2a_pgraph_d3d11.c */
    D3D8_MOD_FRAME_RATE,       /* 30 or 60: gameplay frames a second; only a title that hooks it
                                * reacts (Breakdown: breakdown_frame_vblanks). Read it live: a change
                                * in the menu applies at once */
    D3D8_MOD_COUNT
} D3D8ModId;

/* Buttons for d3d8_mods_input(), and what it asks the title to play. */
#define D3D8_MODS_UP     1u
#define D3D8_MODS_DOWN   2u
#define D3D8_MODS_LEFT   4u
#define D3D8_MODS_RIGHT  8u
#define D3D8_MODS_ACCEPT 16u
#define D3D8_MODS_BACK   32u

typedef enum {
    D3D8_MODS_SOUND_NONE,
    D3D8_MODS_SOUND_MOVE,
    D3D8_MODS_SOUND_ACCEPT,
    D3D8_MODS_SOUND_BACK
} D3D8ModsSound;

int d3d8_mods_get(D3D8ModId id);

/* Widescreen as this run started: the window, the camera and the culling have
 * to agree, so a change in the menu waits for the next launch. */
int d3d8_mods_widescreen(void);

/* Whether this frame is shown wide. The title calls note_gameplay_camera() when
 * its gameplay camera updates and note_camera_built() whenever it builds a
 * camera. Gameplay stays wide while the pause menu keeps building without
 * updating; a moment with no camera at all (a movie, a load) ends it, and
 * everything else keeps its shape between black bars. */
void d3d8_mods_note_gameplay_camera(void);
void d3d8_mods_note_camera_built(void);
int d3d8_mods_wide_view(void);

/* Menu state, from the title's guest thread. list_seen marks the title's
 * options list as on screen this tick; the row and page vanish by themselves
 * a moment after the calls stop, so no exit path of the title can leave
 * them up. */
void d3d8_mods_list_seen(void);
void d3d8_mods_set_row_focus(int focused);

/* Where the Mods row goes, in the guest's 640x480. The default suits a list
 * centred on full-width bars (Breakdown's pause menu). A list laid out
 * otherwise passes its own place, a static the engine keeps a pointer to,
 * from its guest thread while its list is up; NULL goes back to the default. */
typedef struct {
    float top;          /* the row's top edge */
    float text_right;   /* 0: centred text on a full-width bar; else the text ends
                         * here and the focus bar runs in from the left edge */
    float about_x;      /* the row's line while it has focus: left edge, 0 centred */
    float about_y;      /* its vertical middle */
    float cover[4];     /* x0 y0 x1 y1: the title's own line, covered meanwhile */
    float page_cover[4];/* x0 y0 x1 y1 also covered while the page is open; zeros: none */
    int style;          /* 0: the pause menu's look (bars, squared stroked lettering);
                         * 1: the title menu's (serif capitals on a metallic band beside
                         * hexagons, a sans line along the bottom) */
} D3D8ModsRowPlace;
void d3d8_mods_set_row_place(const D3D8ModsRowPlace *place);
void d3d8_mods_open_page(void);
int  d3d8_mods_page_open(void);
D3D8ModsSound d3d8_mods_input(unsigned buttons);

/* Draw over the finished frame, from the presenting thread. Forward declared
 * so this header does not need d3d11.h. */
struct ID3D11RenderTargetView;
void d3d8_mods_draw(struct ID3D11RenderTargetView *rtv, unsigned x, unsigned width, unsigned height);

#ifdef __cplusplus
}
#endif

#endif /* D3D8_MODS_H */
