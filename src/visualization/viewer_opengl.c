/* Olive Press live viewer: X11/GLX + OpenGL, with no GLUT dependency.
 * A fixed-size, low-frequency snapshot protocol keeps rendering independent
 * of the real-time Supervisor; closing this window asks for graceful drain.
 *
 * On systems without DISPLAY/GLX, fall back explicitly to the headless reader.
 * The submission can still run on a remote terminal, while graphical Linux
 * sessions use the required OpenGL elements.
 */
#define _POSIX_C_SOURCE 200809L
#include "process_manager.h"
#include "ipc.h"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Minimal standard GL/GLX declarations for environments that have the GL
 * runtime but omit development headers. On Kali with libgl-dev installed,
 * use the distro headers instead. All declarations are the public GL ABI. */
#if defined(__has_include)
# if __has_include(<GL/gl.h>) && __has_include(<GL/glx.h>)
#  include <GL/gl.h>
#  include <GL/glx.h>
#  define OLIVE_GL_HEADERS 1
# endif
#endif
#ifndef OLIVE_GL_HEADERS
typedef struct __GLXcontextRec *GLXContext;
extern XVisualInfo *glXChooseVisual(Display *, int, int *);
extern GLXContext glXCreateContext(Display *, XVisualInfo *, GLXContext, int);
extern int glXMakeCurrent(Display *, unsigned long, GLXContext);
extern void glXSwapBuffers(Display *, unsigned long);
extern void glXDestroyContext(Display *, GLXContext);
extern void glViewport(int, int, int, int);
extern void glMatrixMode(unsigned int);
extern void glLoadIdentity(void);
extern void glOrtho(double, double, double, double, double, double);
extern void glClearColor(float, float, float, float);
extern void glClear(unsigned int);
extern void glBegin(unsigned int);
extern void glEnd(void);
extern void glVertex2f(float, float);
extern void glColor3f(float, float, float);
#define GLX_RGBA 4
#define GLX_DOUBLEBUFFER 5
#define GL_PROJECTION 0x1701
#define GL_MODELVIEW 0x1700
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_QUADS 0x0007
#endif

#define W 1100
#define H 690

static const char *names[NUM_STAGES] = {
    "RECEPTION", "CLEANING", "WASHING", "CRUSHING", "MALAXATION", "PRESSING"
};

static void rect(float x, float y, float w, float h, float r, float g, float b)
{
    glColor3f(r, g, b);
    glBegin(GL_QUADS);
    glVertex2f(x,y); glVertex2f(x+w,y);
    glVertex2f(x+w,y+h); glVertex2f(x,y+h);
    glEnd();
}

static unsigned long rgb(Display *d, Colormap cm, int red, int green, int blue)
{
    XColor c = {0};
    c.red = (unsigned short)(red * 257);
    c.green = (unsigned short)(green * 257);
    c.blue = (unsigned short)(blue * 257);
    c.flags = DoRed | DoGreen | DoBlue;
    if (XAllocColor(d, cm, &c)) return c.pixel;
    return WhitePixel(d, DefaultScreen(d));
}

static void draw_text(Display *d, Window win, GC gc, unsigned long color,
                      int x, int y, const char *s)
{
    XSetForeground(d, gc, color);
    XDrawString(d, win, gc, x, y, s, (int)strlen(s));
}

static const char *mode_name(SystemMode mode)
{
    switch (mode) {
    case SYSTEM_RUNNING: return "RUNNING";
    case SYSTEM_PAUSED: return "PAUSED";
    case SYSTEM_SHUTTING_DOWN: return "SHUTTING DOWN";
    case SYSTEM_DRAINING: return "DRAINING";
    case SYSTEM_EMERGENCY: return "EMERGENCY";
    case SYSTEM_FINISHED: return "FINISHED";
    default: return "INITIALIZING";
    }
}

static const char *state_name(MachineState m)
{
    switch (m) {
    case MS_RUNNING: return "ACTIVE";
    case MS_PAUSED: return "PAUSED";
    case MS_FINISHED: return "FINISHED";
    case MS_ERROR: return "ERROR";
    default: return "WAITING";
    }
}

static void render(Display *d, Window win, GC gc, Colormap cm,
                   unsigned long white, unsigned long muted,
                   const Snapshot *s, int have_snapshot)
{
    char buf[128];
    glViewport(0, 0, W, H);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, W, H, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glClearColor(0.055f, 0.075f, 0.102f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    rect(0,0,W,99,0.091f,0.135f,0.164f);
    rect(28,27,9,47,0.39f,0.72f,0.40f);
    rect(30,123,W-60,4,0.16f,0.24f,0.29f);
    for (int i=0;i<NUM_STAGES;i++) {
        int col=i%3, row=i/3;
        float x=30+col*355, y=151+row*202;
        rect(x,y,333,180,0.10f,0.15f,0.19f);
        rect(x,y,333,5,0.19f,0.28f,0.34f);
        if (have_snapshot) {
            if (!s->worker_alive[i]) rect(x+16,y+44,8,8,0.46f,0.52f,0.56f);
            else if (s->worker_state[i]==MS_ERROR || s->level[i]==LEVEL_CRITICAL)
                rect(x+16,y+44,8,8,0.96f,0.30f,0.29f);
            else if (s->level[i]==LEVEL_WARNING || s->worker_state[i]==MS_PAUSED)
                rect(x+16,y+44,8,8,0.99f,0.70f,0.23f);
            else rect(x+16,y+44,8,8,0.40f,0.78f,0.51f);
        }
    }
    rect(30,584,1040,73,0.09f,0.15f,0.19f);
    if (have_snapshot && s->injected>0) {
        float f=(float)s->completed/(float)s->injected;
        if(f>1)f=1;
        if(f<0)f=0;
        rect(51,633,997*f,8,0.36f,0.76f,0.49f);
    }
    glXSwapBuffers(d,win);
    /* Draw labels on the front buffer through X11, above OpenGL geometry.
     * This avoids any GLUT bitmap-font dependency. */
    draw_text(d,win,gc,white,53,43,"OLIVE PRESS  /  LIVE FACTORY MONITOR");
    draw_text(d,win,gc,muted,53,64,"Six independent Linux workers  |  OpenGL / GLX visualization");
    snprintf(buf,sizeof(buf),"SYSTEM: %s",have_snapshot?mode_name(s->mode):"STARTING");
    draw_text(d,win,gc,white,873,47,buf);
    if (have_snapshot) {
        snprintf(buf,sizeof(buf),"BATCHES: %d IN  /  %d DONE",s->injected,s->completed);
        draw_text(d,win,gc,white,53,116,buf);
        snprintf(buf,sizeof(buf),"QC PROCESS: %s",
                 s->worker_alive[QUALITY_CONTROL]?"ONLINE":"OFFLINE");
        draw_text(d,win,gc,muted,820,116,buf);
    } else draw_text(d,win,gc,muted,53,116,"Waiting for Supervisor snapshots...");
    for (int i=0;i<NUM_STAGES;i++) {
        int x=30+(i%3)*355, y=151+(i/3)*202;
        snprintf(buf,sizeof(buf),"%d  %s",i+1,names[i]);
        draw_text(d,win,gc,white,x+20,y+27,buf);
        if (have_snapshot) {
            snprintf(buf,sizeof(buf),"STATUS: %s",state_name(s->worker_state[i]));
            draw_text(d,win,gc,muted,x+37,y+52,buf);
            if (s->temperature[i]>=0) {
                snprintf(buf,sizeof(buf),"TEMP      %.1f C",s->temperature[i]);
                draw_text(d,win,gc,white,x+20,y+89,buf);
                snprintf(buf,sizeof(buf),"PRESSURE  %.2f bar",s->pressure[i]);
                draw_text(d,win,gc,white,x+20,y+116,buf);
                snprintf(buf,sizeof(buf),"QC: %s",s->level[i]==LEVEL_CRITICAL?"CRITICAL":
                         s->level[i]==LEVEL_WARNING?"WARNING":"NORMAL");
                draw_text(d,win,gc,white,x+20,y+146,buf);
            } else draw_text(d,win,gc,muted,x+20,y+110,"Awaiting sensor data");
        } else draw_text(d,win,gc,muted,x+20,y+107,"Initializing...");
    }
    draw_text(d,win,gc,white,52,610,"PRODUCTION PROGRESS");
    draw_text(d,win,gc,muted,724,610,"ESC / CLOSE WINDOW: GRACEFUL STOP");
    draw_text(d,win,gc,muted,51,652,"______________________________________________________________________________________________________________________________________");
    XFlush(d);
    (void)cm;
}

static int headless(int snapshot_fd, int close_fd)
{
    if (getenv("OLIVE_REQUIRE_OPENGL")) {
        fprintf(stderr,"[VIEWER] GLX required but unavailable\n");
        return 2;
    }
    fprintf(stderr,"[VIEWER] OpenGL unavailable: using headless snapshot consumer\n");
    return viewer_headless_main(snapshot_fd, close_fd);
}

int viewer_main(int snapshot_fd, int close_fd)
{
    if(snapshot_fd<0||close_fd<0)return 2;
    Display *d=XOpenDisplay(NULL);
    if(!d)return headless(snapshot_fd,close_fd);
    int screen=DefaultScreen(d);
    int attrs[]={GLX_RGBA,GLX_DOUBLEBUFFER,0};
    XVisualInfo *vi=glXChooseVisual(d,screen,attrs);
    if(!vi){XCloseDisplay(d);return headless(snapshot_fd,close_fd);}
    Colormap cm=XCreateColormap(d,RootWindow(d,screen),vi->visual,AllocNone);
    XSetWindowAttributes wa={0};
    wa.colormap=cm;
    wa.event_mask=ExposureMask|KeyPressMask|StructureNotifyMask;
    Window win=XCreateWindow(d,RootWindow(d,screen),50,50,W,H,0,
                             vi->depth,InputOutput,vi->visual,
                             CWColormap|CWEventMask,&wa);
    XStoreName(d,win,"Olive Press - Real-Time Factory Monitor (OpenGL)");
    Atom wm_delete=XInternAtom(d,"WM_DELETE_WINDOW",False);
    XSetWMProtocols(d,win,&wm_delete,1);
    XMapWindow(d,win);
    GLXContext gl=glXCreateContext(d,vi,NULL,True);
    XFree(vi);
    if(!gl||!glXMakeCurrent(d,win,gl)) {
        if(gl)glXDestroyContext(d,gl);
        XDestroyWindow(d,win);XFreeColormap(d,cm);XCloseDisplay(d);
        return headless(snapshot_fd,close_fd);
    }
    GC gc=XCreateGC(d,win,0,NULL);
    unsigned long white=rgb(d,cm,233,245,248);
    unsigned long muted=rgb(d,cm,166,190,201);
    Snapshot s={0};
    int have_snapshot=0,request_sent=0,done=0,exit_code=0;
    fprintf(stderr,"[VIEWER] OpenGL/GLX window initialized\n");
    if(ipc_send_viewer_ready(close_fd)!=IPC_OK){exit_code=1;done=1;}
    while(!done) {
        while(XPending(d)) {
            XEvent ev;
            XNextEvent(d,&ev);
            if(ev.type==ClientMessage && (Atom)ev.xclient.data.l[0]==wm_delete)
                request_sent=1;
            if(ev.type==KeyPress) {
                KeySym sym=XLookupKeysym(&ev.xkey,0);
                if(sym==XK_Escape||sym==XK_q||sym==XK_Q)request_sent=1;
            }
        }
        if(request_sent){
            if(ipc_send_close_request(close_fd)!=IPC_OK)exit_code=1;
            break;
        }
        struct pollfd p={.fd=snapshot_fd,.events=POLLIN};
        int r=poll(&p,1,65);
        if(r<0 && errno!=EINTR){exit_code=1;break;}
        if(r>0) {
            if(p.revents&(POLLERR|POLLNVAL)){exit_code=1;break;}
            if(p.revents&(POLLIN|POLLHUP)) {
                r=ipc_recv_snapshot(snapshot_fd,&s);
                if(r==IPC_OK)have_snapshot=1;
                else if(r==IPC_EOF)break;
                else if(r==IPC_ERROR){exit_code=1;break;}
            }
        }
        render(d,win,gc,cm,white,muted,&s,have_snapshot);
    }
    XFreeGC(d,gc);
    glXMakeCurrent(d,None,NULL);
    glXDestroyContext(d,gl);
    XDestroyWindow(d,win);
    XFreeColormap(d,cm);
    XCloseDisplay(d);
    return exit_code;
}
