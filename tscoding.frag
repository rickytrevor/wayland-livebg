// Shadertoy conventions: livebg supplies the uniforms, the output and main().
void mainImage(out vec4 col, in vec2 pos) {
    vec2 p = (2.0 * pos - iResolution.xy) / iResolution.y;
    float l = 4.0 - 4.0 * abs(0.7 - dot(p, p));
    vec2 v = p * l;

    vec4 o = vec4(0.0);
    for (float i = 1.0; i < 8.0; i++) {
        o += (sin(v.xyyx) + 1.0) * abs(v.x - v.y);
        v += cos(v.yx * i + i + iTime) / i + 0.7;
    }

    vec4 c = exp(l - 4.0 - p.y * vec4(-1.0, 1.0, 2.0, 0.0)) / max(o, 1e-4);
    // the min() keeps tanh() from overflowing on some drivers
    col = vec4(tanh(min(5.0 * c.rgb, 10.0)), 1.0);
}
