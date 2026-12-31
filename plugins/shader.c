/* Shadertoy-style fragment shaders, drawn at each monitor's own resolution.
 *
 * NAME.frag is the Image tab. NAME.a.frag to NAME.d.frag next to it are the
 * buffers and NAME.common.frag is the Common tab, all optional. Shadertoy keeps
 * the inputs outside the code, here they are comments in each file:
 *     // iChannel0: a
 *     // iChannel1: b nearest repeat mipmap
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../livebg.h"

#define PASSES 5
#define IMAGE 4 /* drawn last, after buffers 0 to 3 */

static const char *VERT =
    "#version 330 core\n"
    "void main(){ vec2 p=vec2((gl_VertexID<<1)&2, gl_VertexID&2);\n"
    "  gl_Position=vec4(p*2.0-1.0,0,1); }\n";
static const char *HEAD =
    "#version 330 core\n"
    "#extension GL_ARB_shading_language_packing : enable\n" /* in GLSL ES 3.0, so in WebGL */
    "out vec4 livebg_out;\n"
    "uniform vec3 iResolution; uniform float iTime; uniform float iTimeDelta;\n"
    "uniform float iFrameRate; uniform int iFrame; uniform vec4 iMouse; uniform vec4 iDate;\n"
    "uniform vec3 iChannelResolution[4]; uniform float iChannelTime[4];\n"
    "uniform sampler2D iChannel0; uniform sampler2D iChannel1;\n"
    "uniform sampler2D iChannel2; uniform sampler2D iChannel3;\n"
    "#line 1\n";
static const char *TAIL =
    "\nvoid main(){ vec4 c=vec4(0); mainImage(c,gl_FragCoord.xy);\n"
    "  livebg_out=c; }\n";
static const char *IMAGE_TAIL =
    "\nvoid main(){ vec4 c=vec4(0); mainImage(c,gl_FragCoord.xy);\n"
    "  livebg_out=vec4(c.rgb,1); }\n";

struct channel { int from; bool nearest, repeat, mipmap; }; /* from: -1 for none */
static struct pass { char *source; struct channel in[4]; bool mipmap; } passes[PASSES];
static char *common;

struct view {
    GLuint prog[PASSES], samplers[PASSES][4];
    GLuint tex[IMAGE][2], fbo[IMAGE][2];
    int front[IMAGE]; /* the finished one of the two */
    double last;
    int frame;
};

static char *read_file(const char *path)
{
    char *text = NULL;
    size_t size = 0;
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    if (getdelim(&text, &size, 0, f) < 0) { free(text); text = NULL; }
    fclose(f);
    return text;
}

static bool find_channels(int n)
{
    struct pass *p = &passes[n];
    for (int i = 0; i < 4; i++) p->in[i].from = -1;
    for (const char *l = p->source; l; l = strchr(l, '\n')) {
        char line[128], from, after = 0;
        int i;
        l += *l == '\n';
        snprintf(line, sizeof line, "%.*s", (int)strcspn(l, "\r\n"), l);
        if (sscanf(line, " // iChannel%1d : %c%c", &i, &from, &after) < 2 || i > 3) continue;
        from |= 32;
        if (from < 'a' || from > 'd' || (after && after != ' ')) continue; /* just a comment */
        if (!passes[from - 'a'].source) {
            fprintf(stderr, "livebg: there is no such buffer: %s\n", line);
            return false;
        }
        p->in[i] = (struct channel){ from - 'a', strstr(line, "nearest"),
                                     strstr(line, "repeat"), strstr(line, "mipmap") };
        passes[from - 'a'].mipmap |= p->in[i].mipmap;
    }
    return true;
}

static bool shader_start(const struct livebg *lb)
{
    const char *file = lb->argv[0] ? lb->argv[0] : "";
    passes[IMAGE].source = read_file(file);
    if (!passes[IMAGE].source) {
        fprintf(stderr, "livebg: cannot read shader %s\n", file);
        return false;
    }
    const char *ext = strrchr(file, '.');
    if (ext && !strchr(ext, '/')) {
        char path[4096];
        for (int i = 0; i < IMAGE; i++) {
            snprintf(path, sizeof path, "%.*s.%c%s", (int)(ext - file), file, 'a' + i, ext);
            passes[i].source = read_file(path);
        }
        snprintf(path, sizeof path, "%.*s.common%s", (int)(ext - file), file, ext);
        common = read_file(path);
    }
    for (int i = 0; i < PASSES; i++)
        if (passes[i].source && !find_channels(i)) return false;
    return true;
}

static bool compile(GLuint prog, GLenum type, const char **src, int n, const char *name)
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
        fprintf(stderr, "livebg: %s does not compile:\n%s", name, log);
    }
    return ok;
}

static bool build(struct view *v, int n)
{
    static const char *names[] = { "buffer a", "buffer b", "buffer c", "buffer d", "shader" };
    const char *frag[] = { HEAD, common ? common : "", "\n#line 1\n", passes[n].source,
                           n == IMAGE ? IMAGE_TAIL : TAIL };
    GLuint prog = v->prog[n] = glCreateProgram();
    GLint ok;
    if (!compile(prog, GL_VERTEX_SHADER, &VERT, 1, names[n]) ||
        !compile(prog, GL_FRAGMENT_SHADER, frag, 5, names[n]))
        return false;
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) { fprintf(stderr, "livebg: %s does not link\n", names[n]); return false; }

    glUseProgram(prog);
    glGenSamplers(4, v->samplers[n]);
    for (int i = 0; i < 4; i++) {
        const struct channel *c = &passes[n].in[i];
        GLint wrap = c->repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE;
        char name[16];
        snprintf(name, sizeof name, "iChannel%d", i);
        glUniform1i(glGetUniformLocation(prog, name), i);
        glSamplerParameteri(v->samplers[n][i], GL_TEXTURE_WRAP_S, wrap);
        glSamplerParameteri(v->samplers[n][i], GL_TEXTURE_WRAP_T, wrap);
        glSamplerParameteri(v->samplers[n][i], GL_TEXTURE_MAG_FILTER, c->nearest ? GL_NEAREST : GL_LINEAR);
        glSamplerParameteri(v->samplers[n][i], GL_TEXTURE_MIN_FILTER,
                            c->mipmap ? GL_LINEAR_MIPMAP_LINEAR : c->nearest ? GL_NEAREST : GL_LINEAR);
    }
    return true;
}

static bool make_buffer(struct view *v, int n, int width, int height)
{
    glGenTextures(2, v->tex[n]);
    glGenFramebuffers(2, v->fbo[n]);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, v->tex[n][i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, width, height, 0, GL_RGBA, GL_FLOAT, NULL);
        glBindFramebuffer(GL_FRAMEBUFFER, v->fbo[n][i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, v->tex[n][i], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            fprintf(stderr, "livebg: cannot make a %dx%d buffer\n", width, height);
            return false;
        }
        glClearBufferfv(GL_COLOR, 0, (float[4]){ 0 });
        if (passes[n].mipmap) glGenerateMipmap(GL_TEXTURE_2D);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

static bool shader_attach(struct livebg_output *o)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static bool broken; /* say so only once */
    struct view *v = o->data = calloc(1, sizeof *v);
    pthread_mutex_lock(&lock);
    for (int i = 0; i < PASSES && !broken; i++)
        if (passes[i].source)
            broken = !build(v, i) || (i != IMAGE && !make_buffer(v, i, o->width, o->height));
    bool ok = !broken;
    pthread_mutex_unlock(&lock);
    return ok;
}

static void draw_pass(struct livebg_output *o, int n, const struct tm *tm)
{
    struct view *v = o->data;
    GLuint prog = v->prog[n];
    double delta = o->time - v->last;
    float sizes[4][3] = { 0 }, times[4];
    glUseProgram(prog);
    for (int i = 0; i < 4; i++) {
        int from = passes[n].in[i].from;
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, from < 0 ? 0 : v->tex[from][v->front[from]]);
        glBindSampler(i, v->samplers[n][i]);
        times[i] = o->time;
        if (from >= 0) {
            sizes[i][0] = o->width;
            sizes[i][1] = o->height;
            sizes[i][2] = 1;
        }
    }
    glUniform3fv(glGetUniformLocation(prog, "iChannelResolution"), 4, sizes[0]);
    glUniform1fv(glGetUniformLocation(prog, "iChannelTime"), 4, times);
    glUniform3f(glGetUniformLocation(prog, "iResolution"), o->width, o->height, 1);
    glUniform1f(glGetUniformLocation(prog, "iTime"), o->time);
    glUniform1f(glGetUniformLocation(prog, "iTimeDelta"), delta);
    glUniform1f(glGetUniformLocation(prog, "iFrameRate"), delta > 0 ? 1 / delta : 60);
    glUniform1i(glGetUniformLocation(prog, "iFrame"), v->frame);
    glUniform4f(glGetUniformLocation(prog, "iDate"), tm->tm_year + 1900, tm->tm_mon,
                tm->tm_mday, tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

static void shader_draw(struct livebg_output *o)
{
    struct view *v = o->data;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    for (int i = 0; i < IMAGE; i++) {
        if (!passes[i].source) continue;
        int back = !v->front[i];
        glBindFramebuffer(GL_FRAMEBUFFER, v->fbo[i][back]);
        draw_pass(o, i, &tm);
        v->front[i] = back;
        if (passes[i].mipmap) {
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, v->tex[i][back]);
            glGenerateMipmap(GL_TEXTURE_2D);
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    draw_pass(o, IMAGE, &tm);
    v->last = o->time;
    v->frame++;
}

const struct livebg_plugin livebg_plugin = {
    .api = LIVEBG_API, .fps = 30,
    .start = shader_start, .attach = shader_attach, .draw = shader_draw,
};
