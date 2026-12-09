/* adaWM — minimal X11 window manager
• Copyright 2026 io2349io
• Licensed under the Apache License, Version 2.0. See LICENSE file in repository root.*/

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/Xft/Xft.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <X11/extensions/shape.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

#define TITLE           30
#define BTN             14
#define MAX_CLIENTS     256
#define FONT            "Sans:size=10:bold"
#define CORNER_RADIUS   12
#define SNAP_THRESHOLD  25
#define MIN_W           120
#define MIN_H           50

#define COLOR_BLUE       "#3b82f6"
#define COLOR_FRAME_BG   "#1a1a1a"
#define COLOR_TEXT       "#e0e0e0"
#define COLOR_INACTIVE   "#444444"
#define COLOR_RED        "#ff5f56"
#define COLOR_YELLOW     "#ffbd2e"
#define COLOR_GREEN      "#27c93f"

#define WORKSPACES 9

#define BTN_CLOSE     1
#define BTN_MINIMIZE  2
#define BTN_MAXIMIZE  3

typedef struct {
    Window win, frame;
    int x, y, w, h;
    int screen;

    int workspace;
    int floating;
    int ontop;

    int minimized;
    int maximized;
    int tiled;
    int sx, sy, sw, sh;
    int ignore_unmap;
    int shape_w, shape_h, shape_rad;

    char title[256];
} Client;

typedef struct {
    unsigned int mod;
    KeySym sym;
    void (*fn)(int);
    int arg;
    KeyCode code;
} Key;

static Display  *dpy = NULL;
static Window    root;
static int       scr, scr_w, scr_h;
static Atom      wm_proto, wm_delete, wm_state, net_wm_name, utf8_string;
static Atom      net_supported, net_client_list, net_active_win, net_supporting_wm_check;
static Atom      net_num_desktops, net_current_desktop;
static Client   *clients[MAX_CLIENTS];
static int       nclients = 0;
static Visual   *visual;
static Colormap  colormap;
static XftFont  *xfont = NULL;
static XftColor  xft_fg;
static GC        gc;
static int       has_shape = 0;

static int current_workspace = 0;
static unsigned long frame_bg_pixel, blue_pixel, inactive_pixel;
static unsigned long btn_red_pixel, btn_yellow_pixel, btn_green_pixel;
static int     dragging = 0, resizing = 0;
static int     start_x, start_y, win_x, win_y, start_w, start_h;
static Window  focused_win = None;
static Cursor  cursor_normal;
static unsigned int numlockmask = 0;
static int     wm_detected = 0;

#define CLEANMASK(m) ((m) & ~(numlockmask | LockMask) & \
    (ShiftMask|ControlMask|Mod1Mask|Mod2Mask|Mod3Mask|Mod4Mask|Mod5Mask))

static void sigchld_handler(int sig) {
    (void)sig;
    int saved = errno;
    while (waitpid(-1, NULL, WNOHANG) > 0);
    errno = saved;
}

static void spawn(char *const argv[]) {
    if (fork() == 0) {
        if (dpy) close(ConnectionNumber(dpy));
        setsid();
        execvp(argv[0], argv);
        _exit(1);
    }
}

static void run_autostart(void) {
    char *home = getenv("HOME");
    if (!home) return;

    char path[512];
    snprintf(path, sizeof(path), "%s/.config/adawm/autostart.sh", home);
    if (access(path, X_OK) != 0) return;

    if (fork() == 0) {
        if (dpy) close(ConnectionNumber(dpy));
        setsid();
        execl(path, path, (char *)NULL);
        _exit(1);
    }
}

static unsigned long alloc_color(const char *name) {
    XColor xc;
    if (!XParseColor(dpy, colormap, name, &xc)) return BlackPixel(dpy, scr);
    if (!XAllocColor(dpy, colormap, &xc)) return BlackPixel(dpy, scr);
    return xc.pixel;
}

static Client *get_client(Window w) {
    if (w == None) return NULL;
    for (int i = 0; i < nclients; i++)
        if (clients[i] && (clients[i]->win == w || clients[i]->frame == w))
            return clients[i];
    return NULL;
}

static void update_client_list(void) {
    Window wins[MAX_CLIENTS];
    for (int i = 0; i < nclients; i++) wins[i] = clients[i]->win;
    XChangeProperty(dpy, root, net_client_list, XA_WINDOW, 32, PropModeReplace,
                    (unsigned char *)wins, nclients);
}

static void set_wm_state(Client *c, long state) {
    long data[2] = { state, None };
    XChangeProperty(dpy, c->win, wm_state, wm_state, 32, PropModeReplace,
                    (unsigned char *)data, 2);
}

static void fetch_title(Client *c) {
    Atom actual; int fmt; unsigned long n, left;
    unsigned char *data = NULL;
    c->title[0] = '\0';

    if (XGetWindowProperty(dpy, c->win, net_wm_name, 0, 255, False, utf8_string,
                           &actual, &fmt, &n, &left, &data) == Success && data) {
        if (n > 0) snprintf(c->title, sizeof(c->title), "%s", (char *)data);
        XFree(data);
    }
    if (!c->title[0]) {
        XTextProperty tp;
        if (XGetWMName(dpy, c->win, &tp) && tp.value) {
            snprintf(c->title, sizeof(c->title), "%s", (char *)tp.value);
            XFree(tp.value);
        }
    }
    if (!c->title[0]) snprintf(c->title, sizeof(c->title), "Window");
}

static void send_close(Window w) {
    Atom *protos = NULL;
    int n = 0, found = 0;
    if (XGetWMProtocols(dpy, w, &protos, &n)) {
        for (int i = 0; i < n; i++)
            if (protos[i] == wm_delete) found = 1;
        XFree(protos);
    }
    if (found) {
        XEvent msg;
        memset(&msg, 0, sizeof(msg));
        msg.xclient.type = ClientMessage;
        msg.xclient.window = w;
        msg.xclient.message_type = wm_proto;
        msg.xclient.format = 32;
        msg.xclient.data.l[0] = (long)wm_delete;
        msg.xclient.data.l[1] = CurrentTime;
        XSendEvent(dpy, w, False, NoEventMask, &msg);
    } else {
        XKillClient(dpy, w);
    }
}

static void send_configure(Client *c) {
    XConfigureEvent ce;
    memset(&ce, 0, sizeof(ce));
    ce.type = ConfigureNotify;
    ce.display = dpy;
    ce.event = c->win;
    ce.window = c->win;
    ce.x = c->x;
    ce.y = c->y + TITLE;
    ce.width = c->w;
    ce.height = c->h;
    ce.border_width = 0;
    ce.above = None;
    ce.override_redirect = False;
    XSendEvent(dpy, c->win, False, StructureNotifyMask, (XEvent *)&ce);
}

static void set_shape(Client *c, int rad) {
    if (!has_shape) return;
    int win_w = c->w, win_h = c->h + TITLE;
    if (rad <= 0) {
        XShapeCombineMask(dpy, c->frame, ShapeBounding, 0, 0, None, ShapeSet);
        return;
    }
    if (rad > win_w / 2) rad = win_w / 2;
    if (rad > win_h / 2) rad = win_h / 2;
    int dia = 2 * rad;
    Pixmap mask = XCreatePixmap(dpy, root, win_w, win_h, 1);
    GC mgc = XCreateGC(dpy, mask, 0, NULL);
    XSetForeground(dpy, mgc, 0); XFillRectangle(dpy, mask, mgc, 0, 0, win_w, win_h);
    XSetForeground(dpy, mgc, 1);
    XFillRectangle(dpy, mask, mgc, rad, 0, win_w - dia, win_h);
    XFillRectangle(dpy, mask, mgc, 0, rad, win_w, win_h - dia);
    XFillArc(dpy, mask, mgc, 0, 0, dia, dia, 90 * 64, 90 * 64);
    XFillArc(dpy, mask, mgc, win_w - dia, 0, dia, dia, 0 * 64, 90 * 64);
    XFillArc(dpy, mask, mgc, 0, win_h - dia, dia, dia, 180 * 64, 90 * 64);
    XFillArc(dpy, mask, mgc, win_w - dia, win_h - dia, dia, dia, 270 * 64, 90 * 64);
    XShapeCombineMask(dpy, c->frame, ShapeBounding, 0, 0, mask, ShapeSet);
    XFreePixmap(dpy, mask);
    XFreeGC(dpy, mgc);
}

static void update_shape(Client *c) {
    int rad = (c->maximized || c->tiled) ? 0 : CORNER_RADIUS;
    int fw = c->w, fh = c->h + TITLE;
    if (c->shape_w == fw && c->shape_h == fh && c->shape_rad == rad) return;
    c->shape_w = fw; c->shape_h = fh; c->shape_rad = rad;
    set_shape(c, rad);
}

static void draw_decorations(Client *c) {
    if (!c) return;
    int is_focused = (c->win == focused_win);

    XSetForeground(dpy, gc, frame_bg_pixel);
    XFillRectangle(dpy, c->frame, gc, 0, 0, c->w, TITLE);

    int by = (TITLE - BTN) / 2;
    XSetForeground(dpy, gc, btn_red_pixel);    XFillArc(dpy, c->frame, gc, 12, by, BTN, BTN, 0, 360*64);
    XSetForeground(dpy, gc, btn_yellow_pixel); XFillArc(dpy, c->frame, gc, 34, by, BTN, BTN, 0, 360*64);
    XSetForeground(dpy, gc, btn_green_pixel);  XFillArc(dpy, c->frame, gc, 56, by, BTN, BTN, 0, 360*64);

    int avail = c->w - 80 - 12;
    if (xfont && avail > 0) {
        XftDraw *draw = XftDrawCreate(dpy, c->frame, visual, colormap);
        if (draw) {
            XGlyphInfo ext;
            XftTextExtentsUtf8(dpy, xfont, (FcChar8 *)c->title, strlen(c->title), &ext);
            int tx = (c->w - ext.xOff) / 2; if (tx < 80) tx = 80;
            int ty = (TITLE - (xfont->ascent + xfont->descent)) / 2 + xfont->ascent;
            XRectangle clip = { 80, 0, (unsigned short)avail, TITLE };
            XftDrawSetClipRectangles(draw, 0, 0, &clip, 1);
            XftDrawStringUtf8(draw, &xft_fg, xfont, tx, ty,
                              (FcChar8 *)c->title, strlen(c->title));
            XftDrawDestroy(draw);
        }
    }

    XSetForeground(dpy, gc, is_focused ? blue_pixel : inactive_pixel);
    XSetLineAttributes(dpy, gc, is_focused ? 2 : 1, LineSolid, CapButt, JoinRound);
    XDrawRectangle(dpy, c->frame, gc, 0, 0, c->w - 1, c->h + TITLE - 1);

    update_shape(c);
}

static int button_at(int x, int y) {
    int cy = TITLE / 2;
    int cx[3] = { 12 + BTN / 2, 34 + BTN / 2, 56 + BTN / 2 };
    int r = BTN / 2 + 3;
    for (int i = 0; i < 3; i++) {
        int dx = x - cx[i], dy = y - cy;
        if (dx * dx + dy * dy <= r * r) return i + 1;
    }
    return 0;
}

static void raise_client(Client *c) {
    XRaiseWindow(dpy, c->frame);
    if (c->ontop) return;

    for (int i = 0; i < nclients; i++) {
        Client *o = clients[i];
        if (o != c && o->ontop && o->workspace == current_workspace && !o->minimized)
            XRaiseWindow(dpy, o->frame);
    }
}

static Client *find_focus_candidate(void) {
    for (int i = nclients - 1; i >= 0; i--)
        if (clients[i]->workspace == current_workspace && !clients[i]->minimized)
            return clients[i];
    return NULL;
}

static void set_focus(Client *c) {
    Client *old = get_client(focused_win);
    if (c && (c->minimized || c->workspace != current_workspace)) c = NULL;

    focused_win = c ? c->win : None;
    if (old && old != c) draw_decorations(old);

    if (c) {
        XSetInputFocus(dpy, c->win, RevertToPointerRoot, CurrentTime);
        raise_client(c);
        draw_decorations(c);
        XChangeProperty(dpy, root, net_active_win, XA_WINDOW, 32, PropModeReplace,
                        (unsigned char *)&c->win, 1);
    } else {
        XSetInputFocus(dpy, root, RevertToPointerRoot, CurrentTime);
        XDeleteProperty(dpy, root, net_active_win);
    }
}

static void apply_geometry(Client *c, int x, int y, int w, int h) {
    if (w < MIN_W) w = MIN_W;
    if (h < MIN_H) h = MIN_H;
    if (x == c->x && y == c->y && w == c->w && h == c->h) return;

    int resized = (w != c->w || h != c->h);
    c->tiled = 0;
    c->x = x; c->y = y; c->w = w; c->h = h;

    XMoveResizeWindow(dpy, c->frame, x, y, w, h + TITLE);
    if (resized) XResizeWindow(dpy, c->win, w, h);
    send_configure(c);

    if (resized) draw_decorations(c);
    else update_shape(c);
}

static void toggle_maximize(Client *c) {
    if (!c || c->minimized) return;

    if (c->maximized) {
        c->maximized = 0;
        apply_geometry(c, c->sx, c->sy, c->sw, c->sh);
    } else {
        c->sx = c->x; c->sy = c->y; c->sw = c->w; c->sh = c->h;
        c->maximized = 1;
        apply_geometry(c, 0, 0, scr_w, scr_h - TITLE);
    }
    draw_decorations(c);
    set_focus(c);
}

static void minimize(Client *c) {
    if (!c || c->minimized) return;
    c->minimized = 1;
    XUnmapWindow(dpy, c->frame);
    set_wm_state(c, IconicState);
    if (focused_win == c->win) set_focus(find_focus_candidate());
}

static void restore(Client *c) {
    if (!c || !c->minimized) return;
    c->minimized = 0;
    XMapWindow(dpy, c->frame);
    set_wm_state(c, NormalState);
}

static void toggle_ontop(Client *c) {
    if (!c) return;
    c->ontop = !c->ontop;
    if (c->ontop) raise_client(c);
}

static void tile_windows(void) {
    int count = 0;
    for (int i = 0; i < nclients; i++)
        if (clients[i]->workspace == current_workspace && !clients[i]->minimized)
            count++;
    if (count == 0) return;

    int width = scr_w / count, idx = 0;
    for (int i = 0; i < nclients; i++) {
        Client *c = clients[i];
        if (c->workspace != current_workspace || c->minimized) continue;

        int x = idx * width;
        int w = (idx == count - 1) ? scr_w - x : width;
        c->maximized = 0;
        apply_geometry(c, x, 0, w, scr_h - TITLE);
        c->tiled = 1;
        draw_decorations(c);
        idx++;
    }
}

static void set_current_desktop(void) {
    long d = current_workspace;
    XChangeProperty(dpy, root, net_current_desktop, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)&d, 1);
}

static void switch_workspace(int ws) {
    if (ws < 0 || ws >= WORKSPACES || ws == current_workspace) return;

    for (int i = 0; i < nclients; i++)
        if (clients[i]->workspace == current_workspace)
            XUnmapWindow(dpy, clients[i]->frame);

    current_workspace = ws;

    for (int i = 0; i < nclients; i++)
        if (clients[i]->workspace == current_workspace && !clients[i]->minimized)
            XMapWindow(dpy, clients[i]->frame);

    set_current_desktop();
    focused_win = None;
    set_focus(find_focus_candidate());
}

static void manage_window(Window w, XWindowAttributes *a, int already_mapped) {
    if (nclients >= MAX_CLIENTS) { XMapWindow(dpy, w); return; }
    Client *c = calloc(1, sizeof(Client));
    if (!c) { XMapWindow(dpy, w); return; }

    c->win = w; c->screen = scr;
    c->x = a->x; c->y = a->y; c->w = a->width; c->h = a->height;
    c->workspace = current_workspace;
    c->floating = 1;

    c->ignore_unmap = already_mapped ? 1 : 0;

    if (c->w < MIN_W) c->w = MIN_W;
    if (c->h < MIN_H) c->h = MIN_H;
    if (c->w > scr_w) c->w = scr_w;
    if (c->h > scr_h - TITLE) c->h = scr_h - TITLE;

    if (!already_mapped && a->x == 0 && a->y == 0) {
        c->x = (scr_w - c->w) / 2;
        c->y = (scr_h - c->h - TITLE) / 2;
    }
    if (c->x < 0) c->x = 0;
    if (c->y < 0) c->y = 0;

    fetch_title(c);
    c->frame = XCreateSimpleWindow(dpy, root, c->x, c->y, c->w, c->h + TITLE, 0, 0, frame_bg_pixel);

    XSelectInput(dpy, c->frame, ExposureMask | ButtonPressMask | ButtonReleaseMask |
                 Button1MotionMask | Button3MotionMask |
                 SubstructureRedirectMask | SubstructureNotifyMask);
    XSelectInput(dpy, w, PropertyChangeMask);
    XChangeSaveSet(dpy, w, SetModeInsert);
    XSetWindowBorderWidth(dpy, w, 0);
    XReparentWindow(dpy, w, c->frame, 0, TITLE);
    XMoveResizeWindow(dpy, w, 0, TITLE, c->w, c->h);

    XGrabButton(dpy, Button1, AnyModifier, w, False, ButtonPressMask,
                GrabModeSync, GrabModeAsync, None, None);

    clients[nclients++] = c;
    update_client_list();
    set_wm_state(c, NormalState);

    XMapWindow(dpy, w);
    XMapWindow(dpy, c->frame);
    send_configure(c);
    set_focus(c);
}

static void unmanage(Client *c, int destroyed) {
    int was_focused = (focused_win == c->win);
    Window win = c->win, frame = c->frame;

    if (!destroyed) {
        XGrabServer(dpy);
        XUngrabButton(dpy, AnyButton, AnyModifier, win);
        XSelectInput(dpy, win, NoEventMask);
        XReparentWindow(dpy, win, root, c->x, c->y + TITLE);
        XChangeSaveSet(dpy, win, SetModeDelete);
        set_wm_state(c, WithdrawnState);
        XSync(dpy, False);
        XUngrabServer(dpy);
    }
    XDestroyWindow(dpy, frame);

    for (int i = 0; i < nclients; i++) {
        if (clients[i] == c) {
            memmove(&clients[i], &clients[i + 1], (nclients - i - 1) * sizeof(Client *));
            clients[--nclients] = NULL;
            break;
        }
    }
    free(c);
    update_client_list();

    if (was_focused) {
        focused_win = None;
        set_focus(find_focus_candidate());
    }
}

static void scan_existing_windows(void) {
    Window dummy1, dummy2, *wins = NULL;
    unsigned int n = 0;
    XGrabServer(dpy);
    if (XQueryTree(dpy, root, &dummy1, &dummy2, &wins, &n) && wins) {
        for (unsigned int i = 0; i < n; i++) {
            XWindowAttributes a;
            if (!XGetWindowAttributes(dpy, wins[i], &a)) continue;
            if (a.override_redirect || a.map_state != IsViewable) continue;
            if (get_client(wins[i])) continue;
            manage_window(wins[i], &a, 1);
        }
        XFree(wins);
    }
    XUngrabServer(dpy);
}

static void act_workspace(int ws)  { switch_workspace(ws); }
static void act_tile(int a)        { (void)a; tile_windows(); }
static void act_ontop(int a)       { (void)a; toggle_ontop(get_client(focused_win)); }
static void act_maximize(int a)    { (void)a; toggle_maximize(get_client(focused_win)); }
static void act_minimize(int a)    { (void)a; minimize(get_client(focused_win)); }
static void act_close(int a)       { (void)a; if (focused_win != None) send_close(focused_win); }

static void act_terminal(int a) {
    (void)a;
    char *argv[] = { "xfce4-terminal", NULL };
    spawn(argv);
}

static void act_launcher(int a) {
    (void)a;
    char *argv[] = { "rofi", "-show", "drun", NULL };
    spawn(argv);
}

static void act_cycle(int a) {
    (void)a;
    if (nclients == 0) return;
    int start = -1;
    for (int i = 0; i < nclients; i++)
        if (clients[i]->win == focused_win) { start = i; break; }

    for (int k = 1; k <= nclients; k++) {
        int i = ((start + k) % nclients + nclients) % nclients;
        Client *c = clients[i];
        if (c->win == focused_win || c->workspace != current_workspace) continue;
        restore(c);
        set_focus(c);
        return;
    }
}

static Key keys[] = {
    { Mod1Mask, XK_F4,    act_close,    0, 0 },
    { Mod4Mask, XK_d,     act_close,    0, 0 },
    { Mod1Mask, XK_Tab,   act_cycle,    0, 0 },
    { Mod4Mask, XK_t,     act_tile,     0, 0 },
    { Mod4Mask, XK_a,     act_ontop,    0, 0 },
    { Mod4Mask, XK_Up,    act_maximize, 0, 0 },
    { Mod4Mask, XK_Down,  act_minimize, 0, 0 },
    { Mod4Mask, XK_F11,   act_terminal, 0, 0 },
    { Mod4Mask, XK_space, act_launcher, 0, 0 },
    { Mod4Mask, XK_1, act_workspace, 0, 0 },
    { Mod4Mask, XK_2, act_workspace, 1, 0 },
    { Mod4Mask, XK_3, act_workspace, 2, 0 },
    { Mod4Mask, XK_4, act_workspace, 3, 0 },
    { Mod4Mask, XK_5, act_workspace, 4, 0 },
    { Mod4Mask, XK_6, act_workspace, 5, 0 },
    { Mod4Mask, XK_7, act_workspace, 6, 0 },
    { Mod4Mask, XK_8, act_workspace, 7, 0 },
    { Mod4Mask, XK_9, act_workspace, 8, 0 },
};
#define NKEYS ((int)(sizeof(keys) / sizeof(keys[0])))

static void update_numlock(void) {
    XModifierKeymap *m = XGetModifierMapping(dpy);
    KeyCode nl = XKeysymToKeycode(dpy, XK_Num_Lock);
    numlockmask = 0;
    if (m && nl) {
        for (int i = 0; i < 8; i++)
            for (int j = 0; j < m->max_keypermod; j++)
                if (m->modifiermap[i * m->max_keypermod + j] == nl)
                    numlockmask = 1u << i;
    }
    if (m) XFreeModifiermap(m);
}

static void grab_keys(void) {
    unsigned int extra[4] = { 0, LockMask, numlockmask, numlockmask | LockMask };
    XUngrabKey(dpy, AnyKey, AnyModifier, root);
    for (int i = 0; i < NKEYS; i++) {
        keys[i].code = XKeysymToKeycode(dpy, keys[i].sym);
        if (!keys[i].code) continue;
        for (int j = 0; j < 4; j++)
            XGrabKey(dpy, keys[i].code, keys[i].mod | extra[j], root, True,
                     GrabModeAsync, GrabModeAsync);
    }
}

static void on_map_request(XMapRequestEvent *e) {
    Client *c = get_client(e->window);
    if (c) {
        XMapWindow(dpy, e->window);
        return;
    }
    XWindowAttributes a;
    if (!XGetWindowAttributes(dpy, e->window, &a) || a.override_redirect) return;
    manage_window(e->window, &a, 0);
}

static void on_configure_request(XConfigureRequestEvent *e) {
    Client *c = get_client(e->window);
    if (c && e->window == c->win) {
        if (c->maximized) { send_configure(c); return; }
        int nx = c->x, ny = c->y, nw = c->w, nh = c->h;
        if (e->value_mask & CWX)      nx = e->x;
        if (e->value_mask & CWY)      ny = e->y - TITLE;
        if (e->value_mask & CWWidth)  nw = e->width;
        if (e->value_mask & CWHeight) nh = e->height;
        if (ny < 0) ny = 0;
        if (nx == c->x && ny == c->y && nw == c->w && nh == c->h) send_configure(c);
        else apply_geometry(c, nx, ny, nw, nh);
        return;
    }

    XWindowChanges wc;
    wc.x = e->x; wc.y = e->y;
    wc.width = e->width; wc.height = e->height;
    wc.border_width = e->border_width;
    wc.sibling = e->above; wc.stack_mode = e->detail;
    XConfigureWindow(dpy, e->window, e->value_mask, &wc);
}

static void on_button_press(XButtonEvent *e) {
    Client *c = get_client(e->window);
    if (!c) return;

    if (e->window == c->win) {
        set_focus(c);
        XAllowEvents(dpy, ReplayPointer, CurrentTime);
        return;
    }

    set_focus(c);

    if (e->button == Button1 && e->y < TITLE) {
        switch (button_at(e->x, e->y)) {
        case BTN_CLOSE:    send_close(c->win);   break;
        case BTN_MINIMIZE: minimize(c);          break;
        case BTN_MAXIMIZE: toggle_maximize(c);   break;
        default:

            if (c->maximized) {
                int nx = e->x_root - c->sw / 2;
                if (nx + c->sw > scr_w) nx = scr_w - c->sw;
                if (nx < 0) nx = 0;
                c->maximized = 0;
                apply_geometry(c, nx, 0, c->sw, c->sh);
                draw_decorations(c);
            }
            dragging = 1;
            start_x = e->x_root; start_y = e->y_root;
            win_x = c->x; win_y = c->y;
            break;
        }
    } else if (e->button == Button3 && !c->maximized) {
        resizing = 1;
        start_x = e->x_root; start_y = e->y_root;
        start_w = c->w; start_h = c->h;
    }
}

static void on_motion(XMotionEvent *e) {
    Client *c = get_client(e->window);
    if (!c || e->window != c->frame) return;

    if (dragging) {
        int nx = win_x + (e->x_root - start_x), ny = win_y + (e->y_root - start_y);
        if (nx < SNAP_THRESHOLD && nx > -SNAP_THRESHOLD) nx = 0;
        if (nx + c->w > scr_w - SNAP_THRESHOLD && nx + c->w < scr_w + SNAP_THRESHOLD) nx = scr_w - c->w;
        if (ny < SNAP_THRESHOLD && ny > -SNAP_THRESHOLD) ny = 0;
        if (ny + c->h + TITLE > scr_h - SNAP_THRESHOLD && ny + c->h + TITLE < scr_h + SNAP_THRESHOLD)
            ny = scr_h - (c->h + TITLE);
        if (ny < 0) ny = 0;
        apply_geometry(c, nx, ny, c->w, c->h);
    } else if (resizing && !c->maximized) {
        int nw = start_w + (e->x_root - start_x);
        int nh = start_h + (e->y_root - start_y);
        apply_geometry(c, c->x, c->y, nw, nh);
    }
}

static void on_key_press(XKeyEvent *e) {
    unsigned int state = CLEANMASK(e->state);
    for (int i = 0; i < NKEYS; i++) {
        if (keys[i].code && e->keycode == keys[i].code && state == keys[i].mod) {
            keys[i].fn(keys[i].arg);
            return;
        }
    }
}

static int x_error_handler(Display *d, XErrorEvent *ev) {
    (void)d; (void)ev;
    return 0;
}

static int startup_error_handler(Display *d, XErrorEvent *ev) {
    (void)d;
    if (ev->error_code == BadAccess) wm_detected = 1;
    return 0;
}

static void setup_ewmh(void) {
    net_supported = XInternAtom(dpy, "_NET_SUPPORTED", False);
    net_client_list = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
    net_active_win = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    net_supporting_wm_check = XInternAtom(dpy, "_NET_SUPPORTING_WM_CHECK", False);
    net_num_desktops = XInternAtom(dpy, "_NET_NUMBER_OF_DESKTOPS", False);
    net_current_desktop = XInternAtom(dpy, "_NET_CURRENT_DESKTOP", False);

    Window check_win = XCreateSimpleWindow(dpy, root, 0, 0, 1, 1, 0, 0, 0);
    Atom supported[] = { net_client_list, net_active_win, net_supporting_wm_check,
                         net_wm_name, net_num_desktops, net_current_desktop };
    XChangeProperty(dpy, root, net_supported, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)supported, (int)(sizeof(supported) / sizeof(supported[0])));
    XChangeProperty(dpy, root, net_supporting_wm_check, XA_WINDOW, 32, PropModeReplace,
                    (unsigned char *)&check_win, 1);
    XChangeProperty(dpy, check_win, net_supporting_wm_check, XA_WINDOW, 32, PropModeReplace,
                    (unsigned char *)&check_win, 1);
    XChangeProperty(dpy, check_win, net_wm_name, utf8_string, 8, PropModeReplace,
                    (unsigned char *)"adaWM", 5);

    long n = WORKSPACES;
    XChangeProperty(dpy, root, net_num_desktops, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)&n, 1);
    set_current_desktop();
}

int main(void) {
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i] = NULL;
    if (!(dpy = XOpenDisplay(NULL))) return 1;

    root = DefaultRootWindow(dpy);
    scr = DefaultScreen(dpy);
    scr_w = DisplayWidth(dpy, scr);
    scr_h = DisplayHeight(dpy, scr);

    XSetErrorHandler(startup_error_handler);
    XSelectInput(dpy, root, SubstructureRedirectMask | SubstructureNotifyMask | KeyPressMask);
    XSync(dpy, False);
    if (wm_detected) {
        fprintf(stderr, "adaWM: another window manager is already running\n");
        return 1;
    }
    XSetErrorHandler(x_error_handler);

    visual = DefaultVisual(dpy, scr);
    colormap = DefaultColormap(dpy, scr);

    int shape_ev, shape_err;
    has_shape = XShapeQueryExtension(dpy, &shape_ev, &shape_err);

    cursor_normal = XCreateFontCursor(dpy, XC_left_ptr);
    XDefineCursor(dpy, root, cursor_normal);

    wm_proto = XInternAtom(dpy, "WM_PROTOCOLS", False);
    wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    wm_state = XInternAtom(dpy, "WM_STATE", False);
    net_wm_name = XInternAtom(dpy, "_NET_WM_NAME", False);
    utf8_string = XInternAtom(dpy, "UTF8_STRING", False);
    setup_ewmh();

    frame_bg_pixel = alloc_color(COLOR_FRAME_BG);
    blue_pixel = alloc_color(COLOR_BLUE);
    inactive_pixel = alloc_color(COLOR_INACTIVE);
    btn_red_pixel = alloc_color(COLOR_RED);
    btn_yellow_pixel = alloc_color(COLOR_YELLOW);
    btn_green_pixel = alloc_color(COLOR_GREEN);

    xfont = XftFontOpenName(dpy, scr, FONT);
    XftColorAllocName(dpy, visual, colormap, COLOR_TEXT, &xft_fg);
    gc = XCreateGC(dpy, root, 0, NULL);

    update_numlock();
    grab_keys();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGCHLD, &sa, NULL);

    scan_existing_windows();
    run_autostart();

    XEvent ev;
    while (1) {
        XNextEvent(dpy, &ev);

        switch (ev.type) {
        case MapRequest:
            on_map_request(&ev.xmaprequest);
            break;

        case ConfigureRequest:
            on_configure_request(&ev.xconfigurerequest);
            break;

        case Expose:
            if (ev.xexpose.count == 0) {
                Client *c = get_client(ev.xexpose.window);
                if (c && ev.xexpose.window == c->frame) draw_decorations(c);
            }
            break;

        case PropertyNotify:
            if (ev.xproperty.atom == net_wm_name || ev.xproperty.atom == XA_WM_NAME) {
                Client *c = get_client(ev.xproperty.window);
                if (c) { fetch_title(c); draw_decorations(c); }
            }
            break;

        case ButtonPress:
            on_button_press(&ev.xbutton);
            break;

        case MotionNotify:
            while (XCheckTypedWindowEvent(dpy, ev.xmotion.window, MotionNotify, &ev));
            on_motion(&ev.xmotion);
            break;

        case ButtonRelease:
            dragging = 0;
            resizing = 0;
            break;

        case KeyPress:
            on_key_press(&ev.xkey);
            break;

        case UnmapNotify: {
            Client *c = get_client(ev.xunmap.window);
            if (c && ev.xunmap.window == c->win) {
                if (c->ignore_unmap > 0) c->ignore_unmap--;
                else unmanage(c, 0);
            }
            break;
        }

        case DestroyNotify: {
            Client *c = get_client(ev.xdestroywindow.window);
            if (c && ev.xdestroywindow.window == c->win) unmanage(c, 1);
            break;
        }
        }
    }
    return 0;
}
