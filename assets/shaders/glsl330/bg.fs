#version 330

// Background field with 6 named patterns and smooth crossfade transitions:
//   0 swirl    - domain-warped "wet paint" field
//   1 radial   - concentric rings rotating at different speeds
//   2 grid     - hard-edged pulsing cells
//   3 vortex   - swirl with maximum spin and contrast
//   4 plasma   - flowing silk interference ribbons
//   5 caustics - shimmering cellular caustic waves

varying vec2 fragTexCoord;
uniform sampler2D texture0;
uniform vec4 colDiffuse;

uniform float uTime;
uniform vec3  uCol1;
uniform vec3  uCol2;
uniform vec3  uCol3;
uniform float uContrast;
uniform float uSpin;
uniform int   uPattern;
uniform int   uPrevPattern;
uniform float uBlend;

out vec4 finalColor;

vec3 paintField(vec2 uv, float spin)
{
    uv *= 28.0;
    vec2 uv2 = vec2(uv.x + uv.y);
    float speed = uTime * 0.22;

    for (int i = 0; i < 5; i++) {
        uv2 += sin(max(uv.x, uv.y)) + uv;
        uv += 0.5 * vec2(cos(5.1123314 + 0.353 * uv2.y + speed * 0.131121),
                         sin(uv2.x - 0.113 * speed));
        uv -= cos(uv.x + uv.y) - sin(uv.x * 0.711 - uv.y);
    }

    float contrast = max(uContrast, 3.0);
    float contrast_mod = 0.25 * contrast + 0.5 * spin + 1.4;
    float paint = min(2.0, max(0.0, length(uv) * 0.035 * contrast_mod));

    float c1p = max(0.0, 1.0 - contrast_mod * abs(1.0 - paint));
    float c2p = max(0.0, 1.0 - contrast_mod * abs(paint));
    float c3p = 1.0 - min(1.0, c1p + c2p);

    float base_wash = 0.10 / contrast;
    vec3 col = base_wash * uCol1 +
               (1.0 - base_wash) * (uCol1 * c1p + uCol2 * c2p + uCol3 * c3p);
    col += 0.06 * (contrast - 1.0) * max(c1p, c2p) * (uCol1 + uCol2);
    return col;
}

vec3 radialField(vec2 uv)
{
    float r = length(uv);
    float a = atan(uv.y, uv.x);
    float rings = sin(a * (3.0 + floor(r * 8.0)) + uTime * (0.15 + r * 0.35));
    float bands = sin(r * 26.0 - uTime * 0.25);
    float m = smoothstep(0.25, 0.75, 0.5 + 0.35 * rings * bands);
    return mix(uCol1, uCol2, m) + uCol3 * 0.28 * smoothstep(0.6, 0.0, r);
}

vec3 gridField(vec2 uv)
{
    vec2 cell = fract(uv * 6.0);
    vec2 id = floor(uv * 6.0);
    float wave = sin(id.x * 0.9 + id.y * 1.3 + uTime * 0.4);
    float edge = step(0.06, min(cell.x, cell.y)) *
                 step(0.06, min(1.0 - cell.x, 1.0 - cell.y));
    float lit = step(0.55, 0.5 + 0.5 * wave);
    vec3 base = mix(uCol1, uCol2, lit);
    return mix(uCol3 * 0.65, base, edge);
}

vec3 plasmaField(vec2 uv)
{
    float t = uTime * 0.45;
    float w1 = sin(uv.x * 4.5 + t + sin(uv.y * 3.0 - t * 0.7));
    float w2 = cos(uv.y * 5.2 - t * 0.8 + cos(uv.x * 3.4 + t * 0.5));
    float w3 = sin((uv.x + uv.y) * 3.8 + t * 0.6);
    float m = 0.5 + 0.5 * sin((w1 + w2 + w3) * 1.1);
    float hi = pow(max(0.0, 1.0 - abs(w1 - w2)), 3.0);
    return mix(uCol1, uCol2, smoothstep(0.15, 0.85, m)) + uCol3 * 0.42 * hi;
}

vec3 causticsField(vec2 uv)
{
    vec2 p = uv * 4.2;
    float t = uTime * 0.55;
    float acc = 0.0;
    for (int i = 0; i < 3; i++) {
        float fi = float(i) + 1.0;
        vec2 q = p * fi + vec2(sin(t * 0.4 * fi + p.y), cos(t * 0.35 * fi - p.x));
        acc += abs(sin(q.x) + cos(q.y)) / fi;
    }
    float ridge = smoothstep(1.2, 0.15, acc);
    return mix(uCol1, uCol2, smoothstep(0.0, 1.6, acc)) + uCol3 * ridge * 0.55;
}

vec3 evalPattern(int pat, vec2 uv)
{
    if (pat == 1) return radialField(uv);
    if (pat == 2) return gridField(uv);
    if (pat == 4) return plasmaField(uv);
    if (pat == 5) return causticsField(uv);
    float spin = (pat == 3) ? 1.0 : clamp(uSpin, 0.15, 1.0);
    float uv_len = length(uv);
    float speed = uTime * 0.012 + 302.2;
    float angle = atan(uv.y, uv.x) + speed - 6.0 * (spin * uv_len + 0.15 * (1.0 - spin));
    vec2 warped = vec2(uv_len * cos(angle), uv_len * sin(angle));
    return paintField(warped, spin);
}

void main()
{
    vec2 uv = (fragTexCoord - vec2(0.5)) * vec2(1.7778, 1.0);
    float b = clamp(uBlend, 0.0, 1.0);
    vec3 col = evalPattern(uPattern, uv);
    if (b < 0.999 && uPrevPattern != uPattern) {
        vec3 prevCol = evalPattern(uPrevPattern, uv);
        col = mix(prevCol, col, smoothstep(0.0, 1.0, b));
    }
    finalColor = vec4(col, 1.0);
}
