#version 100
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

// CRT post-process (WebGL/GLES2 dialect of crt.fs).

varying vec2 fragTexCoord;
uniform sampler2D texture0;
uniform vec4 colDiffuse;

uniform vec2  uResolution;
uniform float uTime;
uniform float uIntensity;
uniform float uGlitch;

vec3 sampleCrt(vec2 tc)
{
    vec2 c = tc * 2.0 - vec2(1.0);
    c *= mix(vec2(1.0), vec2(1.04), uIntensity);
    c += (c.yx * c.yx) * c * 0.10 * uIntensity;
    vec2 tc2 = (c + vec2(1.0)) * 0.5;

    if (tc2.x < 0.0 || tc2.x > 1.0 || tc2.y < 0.0 || tc2.y > 1.0)
        return vec3(0.0);

    float t = uTime * 3.0;
    float offset = 0.0;
    if (uGlitch > 0.001) {
        offset = 0.002 * uGlitch *
                 (sin(t * 0.512 + tc2.y * 40.0) +
                  sin(-t * 0.823 + tc2.y * 81.5) +
                  sin(t * 0.333 + tc2.y * 30.3)) / 3.0;
    }
    tc2.x += offset;

    float px = (0.65 * uIntensity) / uResolution.x;
    vec3 col;
    col.r = texture2D(texture0, tc2 + vec2(px, 0.0)).r;
    col.g = texture2D(texture0, tc2).g;
    col.b = texture2D(texture0, tc2 - vec2(px, 0.0)).b;
    return col;
}

void main()
{
    if (uIntensity < 0.001) {
        gl_FragColor = texture2D(texture0, fragTexCoord);
        return;
    }

    vec3 col = sampleCrt(fragTexCoord);

    // Soft, wide 8px scanline bands with a gentle faded trough
    float scan = 0.5 + 0.5 * sin(fragTexCoord.y * uResolution.y * (3.14159265 / 4.0));
    float scanStrength = clamp(uIntensity * 1.0, 0.0, 0.28);
    col *= 1.0 - scanStrength * scan;

    float mask = mod(floor(fragTexCoord.x * uResolution.x), 3.0);
    vec3 phosphor = vec3(
        mask == 0.0 ? 1.06 : 0.96,
        mask == 1.0 ? 1.06 : 0.96,
        mask == 2.0 ? 1.06 : 0.96
    );
    col *= mix(vec3(1.0), phosphor, uIntensity);

    col *= 1.0 + 0.5 * scanStrength;

    float n = fract(sin(dot(fragTexCoord * (mod(uTime, 100.0) + 1.0), vec2(12.9898, 78.233))) * 43758.5453);
    col += (n - 0.5) * 0.03 * uIntensity;

    vec2 v = fragTexCoord - vec2(0.5);
    col *= 1.0 - uIntensity * 0.40 * dot(v, v);

    gl_FragColor = vec4(col, 1.0);
}
