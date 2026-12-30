// Slow aurora-ish domain-warped noise. Shadertoy conventions.
float hash(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
float noise(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash(i), hash(i + vec2(1, 0)), f.x),
               mix(hash(i + vec2(0, 1)), hash(i + vec2(1, 1)), f.x), f.y);
}
float fbm(vec2 p) {
    float v = 0.0, a = 0.5;
    for (int i = 0; i < 5; i++) { v += a * noise(p); p = p * 2.03 + 17.0; a *= 0.5; }
    return v;
}
void mainImage(out vec4 col, in vec2 pos) {
    vec2 p = 2.5 * pos / iResolution.y;
    float t = iTime * 0.08;
    vec2 q = vec2(fbm(p + t), fbm(p + vec2(5.2, 1.3) - t));
    float f = fbm(p + 3.0 * q + vec2(t, -t));
    vec3 c = mix(vec3(0.02, 0.03, 0.10), vec3(0.10, 0.45, 0.55), f);
    c = mix(c, vec3(0.75, 0.20, 0.55), q.y * q.y);
    c += vec3(0.9, 0.7, 0.4) * pow(f, 5.0);
    col = vec4(c, 1.0);
}
