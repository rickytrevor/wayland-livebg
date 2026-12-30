/* Wavelet2GLSL preview (Image tab).
   iChannel0 = Cube A; iChannel1 unused.
   Adapted from Selfie, Tonny Espeset, https://www.shadertoy.com/view/NfXcWB */
vec3 head(vec2 p) {
    const vec2 size = vec2(1024., 577.);
    if (any(lessThan(p, vec2(0))) || any(greaterThanEqual(p, size))) return vec3(0.);
    vec2 st = clamp(p, vec2(.5), size-.5) / 512. - 1.;
    vec3 ycc = textureLod(iChannel0, vec3(1., -st.y, -st.x), 0.).rgb;
    vec3 rgb = vec3(ycc.x + 1.402*ycc.z, ycc.x - .344136*ycc.y - .714136*ycc.z, ycc.x + 1.772*ycc.y) + 128.;
    return clamp(rgb / 255., 0., 1.);
}
// 0 = original foreground only; 1 = composite; 2 = background only.
#define VIEW_MODE 1
#define BACKGROUND_LEVEL 1.0

vec3 background(vec2 p) {
    const vec2 size = vec2(1024., 577.);
    if (any(lessThan(p, vec2(0))) || any(greaterThanEqual(p, size))) return vec3(0.);
    vec2 st = clamp(p, vec2(.5), size-.5) / 512. - 1.;
    vec3 ycc = textureLod(iChannel0, vec3(st.x, 1., st.y), 0.).rgb;
    vec3 rgb = vec3(ycc.x + 1.402*ycc.z, ycc.x - .344136*ycc.y - .714136*ycc.z, ycc.x + 1.772*ycc.y) + 128.;
    return clamp(rgb / 255., 0., 1.);
}
#define JOI_RIM_GLOW .19
#define HOLO_ENABLE  1
#define HOLO_SCAN    0.09
#define HOLO_SWEEP   0.12
#define HOLO_FLICKER 0.025
#define HOLO_TRAIL   0.13
#define HOLO_GLITCH  0.06
#define HOLO_EDGE    0.10
#define HOLO_GHOST   0.14
#define HOLO_LENGTH  1.0
#define PEAK_SCAN 1.0
float peak(vec3 c) {
    return max(c.r,max(c.g,c.b));
}

vec3 composite(vec2 p, vec3 fg, vec3 bg, out vec2 mask) {
    float f = peak(fg), b = peak(bg);
    mask = vec2(1.-smoothstep(.018,.075,b),4.);
    vec3 col = fg+BACKGROUND_LEVEL*bg;

    // Two pixels at the chin have lost coverage in both decoded layers.
    // Restore the background only where both vertical neighbors are open.
    if (p.x >= 714. && p.x < 716. && p.y >= 317. && p.y < 322.
        && f < .17 && b < .10) {
        vec3 left = background(p-vec2(1.,0.));
        vec3 up = background(p-vec2(0.,1.));
        vec3 down = background(p+vec2(0.,1.));
        float open = min(peak(left),min(peak(up),peak(down)));
        col += BACKGROUND_LEVEL*smoothstep(.15,.26,open)
             * (1.-smoothstep(.085,.17,f))*max(.50*left+.25*(up+down)-bg,vec3(0.));
    }
    float repair = 1.-smoothstep(.055,.105,b);
    if (repair <= 0.) return col;

    // Find the outward direction in the decoded background cutout.
    vec2 dx = vec2(1.,0.), dy = vec2(0.,1.);
    vec3 left = background(p-dx), right = background(p+dx);
    vec3 up = background(p-dy), down = background(p+dy);
    vec3 x = peak(left) > peak(right) ? left : right;
    vec3 y = peak(up) > peak(down) ? up : down;
    bool horizontal = peak(x) > peak(y);
    vec3 outer = horizontal ? x : y;
    float outerLevel = peak(outer);
    float edge = repair*smoothstep(.018,.055,outerLevel-b);
    if (edge <= 0.) return col;

    vec2 outward = horizontal ? (peak(left)>peak(right) ? -dx : dx)
                              : (peak(up)>peak(down) ? -dy : dy);
    vec3 farther = background(p+2.*outward);
    outer = mix(outer,farther,smoothstep(.018,.075,peak(farther)-outerLevel));
    float innerLevel = max(peak(head(p-outward)),.85*peak(head(p-2.*outward)));
    float support = smoothstep(.006,.026,max(f,innerLevel));
    float coverage = clamp((f-.004)/max(innerLevel-.004,.016),0.,1.);
    // The foreground already contains its coverage. Restore just the missing
    // background contribution where the decoded cutouts meet.
    vec3 missing = max((1.-coverage)*outer-bg,vec3(0.));
    mask = vec2(mix(mask.x,coverage,edge*support),4.*(1.-edge*support));
    return col+BACKGROUND_LEVEL*edge*support*missing;
}

vec3 compositeAt(vec2 p) {
    vec2 mask;
    return composite(p,head(p),background(p),mask);
}

vec3 fullscreenComposite(vec2 p, float scale, vec3 center) {
    const vec2 size = vec2(1024.,577.);
    vec2 offset = fract(p)-.5;
    // Limit interpolation to the output pixel's footprint at each texel edge.
    vec2 weight = max(vec2(.5)-(vec2(.5)-abs(offset))*scale,0.);
    vec2 tap = clamp(floor(p)+.5+sign(offset),vec2(.5),size-.5);
    vec3 x = center, y = center;
    if (weight.x > 0.) x = compositeAt(vec2(tap.x,p.y));
    if (weight.y > 0.) y = compositeAt(vec2(p.x,tap.y));
    vec3 xy = y;
    if (weight.x > 0. && weight.y > 0.) xy = compositeAt(tap);
    return mix(mix(center,x,weight.x),mix(y,xy,weight.x),weight.y);
}

float hairCoverage(vec2 p, float reference) {
    return clamp((peak(head(p))-.018)/reference,0.,1.);
}

float hairRow(vec2 p, float reference) {
    const vec2 dx = vec2(1.,0.);
    return hairCoverage(p-dx,reference)+hairCoverage(p,reference)
         + hairCoverage(p+dx,reference)-1.5;
}

vec3 wristHair(vec2 p, float scale, vec3 col) {
    // Limit this pass to the vertical hair beside the wrist. The cutout
    // and its fractional coverage come from the photographic samples.
    if (p.x < 369. || p.x >= 399. || p.y < 235. || p.y >= 395.) return col;
    vec2 q = floor(p)+.5;
    const vec2 dx = vec2(1.,0.), dy = vec2(0.,1.);
    vec3 inside = head(q-2.*dx);
    vec3 outside = background(q+2.*dx);
    float reference = peak(inside)-.018;
    if (reference < .18 || peak(outside) < .20) return col;
    if (peak(background(q-2.*dx)) > .10 || peak(head(q+2.*dx)) > .13) return col;

    // Integrate the foreground coverage across each row and interpolate
    // the crossing between rows so the edge does not snap to whole texels.
    float row = hairRow(q,reference);
    float above = hairRow(q-dy,reference);
    float below = hairRow(q+dy,reference);
    float v = p.y-q.y;
    float crossing = mix((above+2.*row+below)*.25,v<0. ? above : below,abs(v));
    float distance = crossing-(p.x-q.x);
    float width = max(.55/scale,.20);
    float a = smoothstep(-width,width,distance);

    vec3 hair = head(q-dx);
    float inner = peak(hair);
    hair = mix(inside,hair*min(peak(inside)/max(inner,.001),2.),smoothstep(.55,.95,inner/max(peak(inside),.001)));
    vec3 edge = mix(BACKGROUND_LEVEL*outside,hair,a);
    float reach = distance < 0. ? 1.65 : .98;
    float influence = (1.-smoothstep(.58,reach,abs(distance)))
                    * smoothstep(235.,241.,p.y)*(1.-smoothstep(385.,395.,p.y));
    return mix(col,edge,influence);
}

vec3 joiRim(vec2 p, vec3 fg, vec3 bg) {
    // Joi's fingers end well before K. The light follows the decoded
    // foreground, and the background cutout keeps it off the interior.
    if (p.x >= 680.) return vec3(0.);
    float outside = smoothstep(.032,.15,peak(bg));
    if (outside <= 0.) return vec3(0.);

    vec2 center = floor(p)+.5;
    vec2 delta = p-center;
    vec3 spill = vec3(0.);
    for (int y = -1; y <= 1; y++) {
        for (int x = -1; x <= 1; x++) {
            vec2 tap = vec2(x,y);
            vec2 d = tap-delta;
            vec3 c = head(center+tap);
            float light = smoothstep(.04,.40,peak(c));
            vec2 falloff = max(vec2(1.)-d*d/2.25,vec2(0.));
            vec2 weight = falloff*falloff;
            spill += light*c*weight.x*weight.y;
        }
    }
    spill = max(spill-.9*fg,vec3(0.));
    return JOI_RIM_GLOW*outside*spill*vec3(.86,.47,1.);
}

#define CITY_GRADE 1.0

vec3 cinematicCity(vec2 p, vec3 fg, vec3 bg) {
    vec2 uv = p/vec2(1024.,577.);
    float luma = dot(bg,vec3(.2126,.7152,.0722));
    float cutout = smoothstep(.015,.095,peak(bg));
    float subject = 1.-smoothstep(.028,.12,peak(fg));
    float right = smoothstep(.56,.98,uv.x);
    float ground = smoothstep(.58,.98,uv.y);
    float distance = exp(-dot((uv-vec2(.81,.59))*vec2(3.1,5.6),
                             (uv-vec2(.81,.59))*vec2(3.1,5.6)));

    // Stretch the existing midtones where the buildings and wet pavement
    // are darkest. Bright signs keep their original luminance.
    float shadows = smoothstep(.016,.09,luma)*(1.-smoothstep(.16,.42,luma));
    vec3 grade = bg*shadows*vec3(.09,.40,.48)*right;
    grade += distance*shadows*vec3(.010,.027,.039);
    grade += right*ground*shadows*vec3(.010,.017,.024);

    // Reveal the original railings, window frames and floor reflections.
    // Fade taps near the cutout so sharpening does not draw an outline.
    if (right > 0. && subject*cutout > .30) {
        const vec2 dx = vec2(2.,0.), dy = vec2(0.,2.);
        vec3 a = background(p-dx), b = background(p+dx);
        vec3 c = background(p-dy), d = background(p+dy);
        float neighbor = min(min(peak(a),peak(b)),min(peak(c),peak(d)));
        float detail = dot(bg-.25*(a+b+c+d),vec3(.2126,.7152,.0722));
        grade += clamp(detail,-.035,.068)*smoothstep(.02,.07,neighbor)
               * right*vec3(.52,.63,.79);
    }
    return grade*(CITY_GRADE*subject*cutout);
}

#define RAIN_LEVEL 1.0
#define SHADOW_LEVEL 1.0

float streetHash(vec2 p) {
    vec3 q = fract(vec3(p.xyx)*.1031);
    q += dot(q,q.yzx+33.33);
    return fract((q.x+q.y)*q.z);
}

float groundShadow(vec2 p) {
    if (p.x < 684. || p.x > 841. || p.y < 543.) return 0.;
    const vec2 feet = vec2(727.,554.);
    vec2 a = (p-vec2(715.,554.5))/vec2(16.,2.8);
    vec2 b = (p-vec2(747.,549.5))/vec2(11.,2.4);
    float contact = max(.44*exp(-dot(a,a)),.36*exp(-dot(b,b)));

    // Project the decoded figure onto the pavement away from Joi.
    float depth = (p.y-feet.y)/.105;
    if (depth <= 0.) return SHADOW_LEVEL*contact;
    vec2 q = vec2(p.x-.35*depth,feet.y-depth);
    float width = 1.8+.022*depth;
    float projected = 0.;
    for (int i = -1; i <= 1; i++) {
        vec2 tap = q+vec2(float(i)*width,0.);
        float darkMatte = 1.-smoothstep(.013,.072,peak(background(tap)));
        float figure = smoothstep(.008,.045,peak(head(tap)));
        projected += darkMatte*figure;
    }
    projected *= .12*smoothstep(0.,13.,depth)*(1.-smoothstep(42.,172.,depth));
    return SHADOW_LEVEL*(contact+(1.-contact)*projected);
}

float fallingRain(vec2 p, vec2 spacing, float speed, float seed, float slant) {
    vec2 q = vec2(p.x+slant*p.y,p.y-speed*iTime)/spacing;
    vec2 cell = floor(q);
    vec2 local = fract(q);
    float lane = streetHash(cell+vec2(seed,19.));
    float drop = streetHash(cell+seed);
    float x = abs(local.x-mix(.13,.87,lane))*spacing.x;
    float y = (local.y-mix(.56,.94,drop))*spacing.y;
    float length = spacing.y*mix(.24,.49,streetHash(cell+vec2(23.,seed)));
    float along = clamp(1.+y/length,0.,1.);
    float width = mix(.23,.48,along)*mix(.72,1.15,lane);
    float streak = 1.-smoothstep(.06,width+.18,x);
    float tail = along*along*(1.-smoothstep(-2.2,.9,y));
    return step(.54,drop)*streak*tail*mix(.6,1.,drop);
}

vec3 streetRain(vec2 p, vec3 bg) {
    if (peak(bg) < .024) return vec3(0.);
    float distant = fallingRain(p,vec2(10.,79.),303.,11.,.23);
    float near = fallingRain(p,vec2(21.,115.),525.,29.,.29);
    float light = smoothstep(.035,.22,peak(bg));
    vec3 rain = (.081*distant+.205*near)*(.45+.55*light)*vec3(.69,.78,1.);

    // Low, elliptical impacts and short specular tails on the wet floor.
    float floorMask = smoothstep(410.,555.,p.y)*smoothstep(616.,731.,p.x);
    if (floorMask > 0.) {
        vec2 grid = vec2(16.,9.);
        vec2 cell = floor(p/grid);
        vec2 adjacent = sign(fract(p/grid)-.5);
        float glint = 0.;
        // The cells only limit the search. Each drop has a new position and
        // timing, and neighboring drops can extend across cell boundaries.
        for (int j = 0; j < 2; j++) {
            for (int i = 0; i < 2; i++) {
                vec2 tile = cell+adjacent*vec2(i,j);
                float seed = streetHash(tile+41.);
                float clock = iTime*mix(1.0,1.8,seed)+streetHash(tile+9.);
                float event = floor(clock);
                vec2 key = tile+event*vec2(17.37,9.23);
                if (streetHash(key+59.) < .36) continue;
                float age = fract(clock);
                vec2 jitter = vec2(streetHash(key+13.),streetHash(key+31.));
                vec2 q = p-grid*(tile+jitter);
                float radius = length(q*vec2(1.,3.2));
                float size = mix(3.1,5.3,streetHash(key+73.));
                float pulse = smoothstep(0.,.08,age)*(1.-smoothstep(.20,.72,age));
                float splash = (1.-smoothstep(.32,1.1,abs(radius-mix(.6,size,age))))*pulse;
                float streak = (1.-smoothstep(.20,.95,abs(q.x)))
                             * smoothstep(-1.,.1,q.y)*(1.-smoothstep(.35,3.8,q.y));
                glint += .099*splash+.048*streak*pulse;
            }
        }
        rain += floorMask*glint*(.48+.52*light)*vec3(.73,.59,1.);
    }
    return RAIN_LEVEL*rain*smoothstep(.024,.09,peak(bg));
}

vec3 officerLighting(vec2 p, vec3 fg, vec3 bg) {
    if (p.x < 697. || p.x >= 787. || p.y < 291.) return vec3(0.);
    float f = peak(fg), b = peak(bg);
    vec3 light = vec3(0.);
    if (p.y < 555. && b < .057 && f > .018) {
        float left = peak(background(p-vec2(1.3,0.)));
        float right = peak(background(p+vec2(1.3,0.)));
        float rim = smoothstep(.033,.12,left-b)*(1.-smoothstep(.02,.057,b));
        rim *= smoothstep(.018,.078,f)*smoothstep(.0,.08,left-right);
        light += rim*vec3(.044,.009,.031);
    }

    float below = p.y-554.;
    if (below <= 0. || below >= 23. || b < .027) return light;
    float ripple = sin(p.y*1.65-iTime*3.1)+.45*sin(p.x*.33+p.y*.76+iTime*2.7);
    vec2 q = vec2(p.x-.15*below+ripple*(.25+.085*below),554.-5.2*below);
    vec2 spread = vec2(.8+.1*below,0.);
    vec3 reflected = .45*head(q)+.275*(head(q-spread)+head(q+spread));
    float fade = smoothstep(.0,2.4,below)*(1.-smoothstep(5.,23.,below));
    float pavement = smoothstep(.027,.09,b)*(1.-smoothstep(.023,.08,f));
    return light+.19*fade*pavement*(.72+.28*ripple/1.45)*reflected*vec3(1.,.52,.83);
}

// Holographic effects in original 1024 x 577 source coordinates.
// The unmodified foreground is always the primary image.
float holoHash(float n) {
    return fract(sin(n*127.1)*43758.5453);
}
vec3 holoSample(vec2 p) {
    if (p.x < 0. || p.x >= 680. || p.y < 0. || p.y >= 577.) return vec3(0.);
    vec3 c = head(p);
    return c*smoothstep(.045,.15,max(c.r,max(c.g,c.b)));
}
vec3 hologram(vec2 p, vec3 col, vec3 fg, vec2 mask, float scale) {
    if (p.x < 0. || p.x >= 680. || p.y < 0. || p.y >= 577.) return col;
    float t = iTime;
    float a = mask.x;
    float lum = dot(fg,vec3(.299,.587,.114));
    float aa = smoothstep(.55,1.15,scale);
    float face = exp(-dot((p-vec2(365.,218.))/vec2(73.,101.),
                         (p-vec2(365.,218.))/vec2(73.,101.)));
    float protect = 1.-.91*smoothstep(.22,.80,face);
    float edge = 1.-smoothstep(0.,2.2,mask.y);
    float interior = smoothstep(.30,.87,a)*(1.-edge)*smoothstep(.08,.30,peak(fg));

    // The plate has a cutout behind Joi. Borrow its ambient color for a
    // translucency cue while keeping the photographic seam intact.
    if (interior > 0.) {
        vec3 ambient = background(vec2(680.,p.y));
        col = mix(col,ambient,.105*interior*protect);
    }

    float wave = sin(p.y*.079+t*1.8+p.x*.018)
               + .40*sin(p.y*.19-t*2.9+p.x*.038);
    float roll = sin(p.y*.027+p.x*.013-t*1.45);
    float scan = cos(6.2831853*(p.y/3.8-t*.85+.18*wave))*aa;
    scan *= (.48+.52*pow(.5+.5*roll,2.));
    float sweep = pow(.5+.5*cos(p.y*.025-t*1.25+p.x*.009),10.);
    float flicker = .65*sin(t*5.7)+.35*sin(t*11.3);
    float modulation = HOLO_SCAN*scan+HOLO_SWEEP*sweep+HOLO_FLICKER*flicker;
    col += fg*protect*(a*max(modulation,0.)+interior*min(modulation,0.));

    // Each tap bends a little more as the echo travels away from Joi.
    float hair = (1.-smoothstep(245.,350.,p.x))*(1.-smoothstep(395.,505.,p.y));
    float phase = .5+.5*sin(p.y*.047-t*.9);
    float width = HOLO_LENGTH*(.89+.31*phase)*(1.+.47*hair);
    float bend = p.y*.091+p.x*.018-t*1.63;
    float ripple = sin(bend)+.28*sin(bend*1.73-t*.9);
    vec3 e0 = holoSample(p+vec2(5.*width,.35*ripple));
    vec3 e1 = holoSample(p+vec2(18.*width,0.));
    float row = floor(p.y/3.);
    float oldWidth = HOLO_LENGTH*(.65+.65*holoHash(row+13.)+.30*phase)*(1.+.62*hair);
    vec3 e2 = holoSample(p+vec2(39.*width,1.35*sin(bend+.65)));
    vec3 e3 = holoSample(p+vec2(74.*width,2.50*sin(bend+1.18)));
    vec3 e4 = holoSample(p+vec2(117.*width,3.8*sin(bend+1.77)));
    vec3 trail = .31*e0+.27*e1+.22*e2+.14*e3+.06*e4;
    float ribbon = .5+.5*cos(p.y*.44+.66*ripple+t*1.35);
    float bands = .12+.88*pow(ribbon,4.);
    float drift = .50+.50*sin(p.x*.026-p.y*.065+t*1.1);
    float power = HOLO_TRAIL*bands*(.45+.55*phase)*(.48+.52*drift)*(1.+.45*hair);
    col += power*(1.-a)*trail*vec3(.78,.57,1.);
    col += power*a*protect*.25*max(trail-fg*.47,vec3(0.));

    float tick = floor(t*5.);
    float gate = step(.93,holoHash(floor(p.y/7.)+tick*71.));
    float envelope = sin(3.14159265*fract(t*5.));
    vec2 tip = (p-vec2(643.,334.))/vec2(52.,16.);
    float finger = exp(-dot(tip,tip));
    vec3 nearGhost = holoSample(p+vec2(5.*oldWidth,0.));
    float outer = max(edge,(1.-a)*smoothstep(.055,.20,peak(nearGhost)));
    float interference = max(finger,.57*outer)*protect;
    if (gate*envelope*interference > 0.) {
        vec3 offsetGhost = holoSample(p+vec2(18.*oldWidth,0.));
        col += HOLO_GLITCH*gate*envelope*interference
             * max(offsetGhost-fg*.56,vec3(0.))*vec3(1.15,.62,1.);
    }
    // Use the same two-beat clock and section levels as the Sound tab.
    float songTime = mod(t,63.*240./BPM);
    float hit = mod(songTime,120./BPM);
    // Each kick starts a top-to-bottom projection scan.
    const float sweepSeconds = .73;
    if (hit < sweepSeconds && PEAK_SCAN > 0.) {
        float gain = lvBeat(barOf(songTime))*lvAll(barOf(songTime))*PEAK_SCAN;
        if (gain > .001) {
            float travel = hit/sweepSeconds;
            float scanY = mix(-22.,599.,travel);
            float slope = .018*(p.x-260.);
            float wobble = 1.6*sin(.023*p.x+hit*21.)+.7*sin(.077*p.x-hit*31.);
            float distance = p.y-scanY+slope+wobble;
            float line = exp(-distance*distance*.50);
            float falloff = exp(-abs(distance)*.19);
            float wake = exp(min(distance,0.)*.095)*(1.-smoothstep(-2.,.4,distance));
            float bars = .5+.5*cos(distance*2.7+.55*sin(.058*p.x+hit*28.));
            float interference = wake*pow(bars,3.);
            float taper = smoothstep(0.,.04,travel)*(1.-smoothstep(.93,1.,travel));
            float detail = mix(.36,1.,protect);
            float coverage = smoothstep(.055,.21,peak(fg))*a;
            vec3 tint = mix(vec3(.64,.37,1.),vec3(.99,.52,.78),smoothstep(.15,.80,fg.r));
            vec3 laser = tint*(.17*line+.042*falloff+.082*interference);
            col += gain*taper*detail*coverage*laser;
            // Small light spill just outside the silhouette as the line passes.
            col += gain*taper*outer*(.014*falloff+.034*line)*vec3(.71,.34,1.);
        }
    }
    col += (HOLO_EDGE+.020*levelEnv(songTime))*edge*vec3(.52,.12,.43)*(.35+.65*lum);
    float ghost = pow(.5+.5*sin(p.y*.085-t*1.7+.3*wave),7.);
    col += HOLO_GHOST*a*protect*ghost*.20*vec3(.35,.10,.55);
    return clamp(col,0.,1.);
}

// Move the decoded index finger and its complementary cutout together.
vec2 indexFingerPoint(vec2 p) {
    if (p.x <= 554. || p.x >= 686. || p.y <= 294. || p.y >= 362.) return p;
    float songTime = mod(iTime,63.*240./BPM);
    float bar = barOf(songTime);
    float sway = -cos(6.2831853*bar*.5);
    float motion = (2.6+2.4*lvArp(bar)+2.0*lvBeat(bar))*lvAll(bar);
    float along = smoothstep(554.,646.,p.x)*(1.-smoothstep(666.,686.,p.x));
    float band = smoothstep(294.,315.,p.y)*(1.-smoothstep(344.,362.,p.y));
    return p+vec2(0.,motion*sway*along*band);
}

vec2 eyelidPoint(vec2 p) {
    bool nearEye = p.x > 330. && p.x < 376. && p.y > 144. && p.y < 181.;
    bool farEye = p.x > 393.5 && p.x < 409. && p.y > 165. && p.y < 188.;
    if (!nearEye && !farEye) return p;
    float clock = iTime+1.;
    float cycle = floor(clock/5.65);
    float age = mod(clock,5.65)-(2.15+.95*streetHash(vec2(cycle,83.)));
    float blink = smoothstep(0.,.079,age)*(1.-smoothstep(.112,.248,age));
    if (blink <= 0.) return p;

    // The far lid is foreshortened. Its visible portion stops at the nose
    // and outer silhouette, so only warp samples covered by the portrait.
    if (farEye) {
        float x = clamp((p.x-395.)/12.,0.,1.);
        float arc = pow(max(0.,4.*x*(1.-x)),.65);
        float upper = mix(172.0,176.1,x)-.85*arc;
        float lower = mix(177.5,177.8,x)+5.6*arc;
        float shape = smoothstep(393.5,396.5,p.x)*(1.-smoothstep(404.5,408.5,p.x));
        float closeY = mix(upper,lower-.40,blink*shape);
        float anchor = upper-5.8;
        if (p.y <= anchor || p.y >= lower) return p;
        float y = p.y < closeY
                ? mix(anchor,upper,(p.y-anchor)/(closeY-anchor))
                : mix(upper,lower,(p.y-closeY)/max(.25,lower-closeY));
        float cutout = max(peak(background(p)),peak(background(vec2(p.x,y))));
        p.y = mix(y,p.y,smoothstep(.035,.12,cutout));
        return p;
    }

    // Move the existing upper lid over the iris and compress the eye opening.
    // Keep the eye corners, eyebrow, and skin beyond the lids anchored.
    float x = clamp((p.x-334.)/40.,0.,1.);
    float span = pow(max(0.,4.*x*(1.-x)),.72);
    float upper = mix(155.1,164.1,x)-3.4*span;
    float lower = mix(156.4,164.7,x)+9.2*span;
    float strength = blink*smoothstep(330.,337.,p.x)*(1.-smoothstep(370.,376.,p.x));
    float lowered = mix(upper,lower-.58,strength);
    float top = upper-10.;
    float bottom = lower+5.5;
    if (p.y <= top || p.y >= bottom) return p;
    if (p.y < lowered) p.y = mix(top,upper,(p.y-top)/(lowered-top));
    else if (p.y < lower) p.y = mix(upper,lower,(p.y-lowered)/max(.3,lower-lowered));
    return p;
}

void mainImage(out vec4 fragColor, in vec2 fragCoord) {
    if (iFrame < 18) { fragColor = vec4(0,0,0,1); return; }
    const vec2 size = vec2(1024., 577.);
    float scale = min(iResolution.x/size.x, iResolution.y/size.y);
    vec2 p = (fragCoord - 0.5*iResolution.xy) / scale + 0.5*size;
    p.y = size.y - p.y;
    if (any(lessThan(p, vec2(0.))) || any(greaterThanEqual(p, size))) { fragColor = vec4(0,0,0,1); return; }
    vec3 fg = head(p);
    vec3 col = fg;
#if VIEW_MODE != 0
    if (iFrame >= 36) {
        vec3 bg = background(p);
#if VIEW_MODE == 2
        col = bg;
#else
        vec2 q = eyelidPoint(indexFingerPoint(p));
        if (q.y != p.y) {
            fg = head(q);
            bg = background(q);
        }
        vec2 mask;
        col = composite(q,fg,bg,mask);
        if (scale > 1.) col = fullscreenComposite(q,scale,col);
        col = wristHair(p,scale,col);
        vec3 city = cinematicCity(p,fg,bg);
        float street = 1.-smoothstep(.025,.12,peak(fg));
        col += joiRim(q,fg,bg)+city;
        col -= street*groundShadow(p)*(BACKGROUND_LEVEL*bg+city);
        col += street*streetRain(p,bg)+officerLighting(p,fg,bg);
#if HOLO_ENABLE
        col = hologram(p,col,fg,mask,scale);
#endif
#endif
    }
#endif
    fragColor = vec4(clamp(col,0.,1.), 1.);
}
