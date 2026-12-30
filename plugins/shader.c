/* Shadertoy-style fragment shaders, drawn at each monitor's own resolution. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "../livebg.h"

static const char *VERT =
    "#version 330 core\n"
    "void main(){ vec2 p=vec2((gl_VertexID<<1)&2, gl_VertexID&2);\n"
    "  gl_Position=vec4(p*2.0-1.0,0,1); }\n";
static const char *HEAD =
    "#version 330 core\n"
    "out vec4 livebg_out;\n"
    "uniform vec3 iResolution; uniform float iTime; uniform float iTimeDelta;\n"
    "uniform int iFrame; uniform vec4 iMouse; uniform vec4 iDate;\n"
    "#line 1\n";
static const char *TAIL =
    "\nvoid main(){ vec4 c=vec4(0); mainImage(c,gl_FragCoord.xy);\n"
    "  livebg_out=vec4(c.rgb,1); }\n";

struct view { GLuint prog; double last; int frame; };

static char *source;

static bool shader_start(const struct livebg *lb)
{
    size_t size = 0;
    FILE *f = lb->argv[0] ? fopen(lb->argv[0], "r") : NULL;
    if (!f || getdelim(&source, &size, 0, f) < 0) {
        fprintf(stderr, "livebg: cannot read shader %s\n", lb->argv[0] ? lb->argv[0] : "");
        return false;
    }
    fclose(f);
    return true;
}

static bool compile(GLuint prog, GLenum type, const char **src, int n)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, n, src, NULL);
    glCompileShader(s);
    glAttachShader(prog, s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "livebg: shader does not compile:\n%s", log);
    }
    return ok;
}

static bool shader_attach(struct livebg_output *o)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static bool broken; /* say so only once */
    struct view *v = o->data = calloc(1, sizeof *v);
    const char *frag[] = { HEAD, source, TAIL };
    pthread_mutex_lock(&lock);
    if (!broken) {
        GLint ok = 0;
        v->prog = glCreateProgram();
        if (compile(v->prog, GL_VERTEX_SHADER, &VERT, 1) &&
            compile(v->prog, GL_FRAGMENT_SHADER, frag, 3)) {
            glLinkProgram(v->prog);
            glGetProgramiv(v->prog, GL_LINK_STATUS, &ok);
            if (!ok) fprintf(stderr, "livebg: shader does not link\n");
        }
        broken = !ok;
    }
    bool ok = !broken;
    pthread_mutex_unlock(&lock);
    return ok;
}

static void shader_draw(struct livebg_output *o)
{
    struct view *v = o->data;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    glUseProgram(v->prog);
    glUniform3f(glGetUniformLocation(v->prog, "iResolution"), o->width, o->height, 1);
    glUniform1f(glGetUniformLocation(v->prog, "iTime"), o->time);
    glUniform1f(glGetUniformLocation(v->prog, "iTimeDelta"), o->time - v->last);
    glUniform1i(glGetUniformLocation(v->prog, "iFrame"), v->frame++);
    glUniform4f(glGetUniformLocation(v->prog, "iDate"), tm.tm_year + 1900, tm.tm_mon,
                tm.tm_mday, tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    v->last = o->time;
}

const struct livebg_plugin livebg_plugin = {
    .api = LIVEBG_API, .fps = 30,
    .start = shader_start, .attach = shader_attach, .draw = shader_draw,
};
