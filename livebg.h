/* livebg plugin API. A plugin is a shared object that exports `livebg_plugin`. */
#pragma once
#include <stdbool.h>
#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#endif
#include <EGL/egl.h>
#include <GL/gl.h>
#include <GL/glext.h>

#define LIVEBG_API 1

/* One monitor. */
struct livebg_output {
    int width, height;
    double time;            /* seconds shown so far, stops while covered */
    void *data;             /* yours */
};

struct livebg {
    char **argv;            /* the file or program and its arguments, NULL-terminated */
    int width, height;      /* --size, or the biggest monitor */
    double fps;             /* --fps, or the plugin's default */
    bool sound, verbose;

    EGLDisplay egl;
    EGLConfig config;
    EGLContext ctx;         /* shared with every monitor's context */

    bool (*covered)(void);  /* nobody can see any monitor: stop working */
    /* Draws a texture (row 0 on top) the way --fit says. For use in draw(). */
    void (*draw_texture)(struct livebg_output *o, GLuint tex, double aspect);
};

/* Everything but api is optional. */
struct livebg_plugin {
    int api;                /* LIVEBG_API */
    double fps;             /* default frame rate cap, 0: wait() sets the pace */

    /* Main thread. On failure print why and return false. */
    bool (*start)(const struct livebg *lb);
    int (*poll)(void);      /* about 20 times a second; -1, or an exit status to quit */
    void (*stop)(void);

    /* One thread per monitor, with an OpenGL 3.3 core context and a vertex array bound. */
    bool (*attach)(struct livebg_output *o);
    bool (*wait)(struct livebg_output *o, double timeout); /* is there a new frame? */
    void (*draw)(struct livebg_output *o);  /* may be asked for the same frame again */
    void (*detach)(struct livebg_output *o);
};

extern const struct livebg_plugin livebg_plugin;
