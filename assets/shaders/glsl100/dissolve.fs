#version 100
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

// Deed-card dissolve / burn shader (WebGL/GLES2 dialect of dissolve.fs).

varying vec2 fragTexCoord;
uniform sampler2D texture0;
uniform vec4 colDiffuse;

uniform float uDissolve;
uniform float uTime;
uniform vec2  uCardSize;
uniform vec4  uBurnCol1;
uniform vec4  uBurnCol2;

void main()
{
    vec4 tex = texture2D(texture0, fragTexCoord) * colDiffuse;
    if (uDissolve < 0.001) {
        gl_FragColor = tex;
        return;
    }

    float adj = (uDissolve * uDissolve * (3.0 - 2.0 * uDissolve)) * 1.02 - 0.01;
    float t = mod(uTime * 10.0, 1000.0) + 20.0;
    float maxDim = max(uCardSize.x, uCardSize.y);
    vec2 floored_uv = floor(fragTexCoord * uCardSize) / maxDim;
    vec2 uv_sc = (floored_uv - 0.5) * 2.3 * maxDim;

    vec2 p1 = uv_sc + 50.0 * vec2(sin(-t / 143.6340), cos(-t / 99.4324));
    vec2 p2 = uv_sc + 50.0 * vec2(cos(t / 53.1532), cos(t / 61.4532));
    vec2 p3 = uv_sc + 50.0 * vec2(sin(-t / 87.53218), sin(-t / 49.0000));

    float field = (1.0 + (
        cos(length(p1) / 19.483) +
        sin(length(p2) / 33.155) * cos(p2.y / 15.73) +
        cos(length(p3) / 27.193) * sin(p3.x / 21.92)
    )) * 0.5;

    float res = (0.5 + 0.5 * cos(adj / 82.612 + (field - 0.5) * 3.14159))
        - (fragTexCoord.x > 0.8 ? (fragTexCoord.x - 0.8) * (5.0 + 5.0 * uDissolve) : 0.0) * uDissolve
        - (fragTexCoord.y > 0.8 ? (fragTexCoord.y - 0.8) * (5.0 + 5.0 * uDissolve) : 0.0) * uDissolve
        - (fragTexCoord.x < 0.2 ? (0.2 - fragTexCoord.x) * (5.0 + 5.0 * uDissolve) : 0.0) * uDissolve
        - (fragTexCoord.y < 0.2 ? (0.2 - fragTexCoord.y) * (5.0 + 5.0 * uDissolve) : 0.0) * uDissolve;

    if (tex.a > 0.01 && uDissolve > 0.01) {
        tex.rgb = mix(tex.rgb, uBurnCol2.rgb, 0.5 * uDissolve);
    }

    if (tex.a > 0.01 && uBurnCol1.a > 0.01 &&
        res < adj + 0.8 * (0.5 - abs(adj - 0.5)) && res > adj) {
        if (res < adj + 0.45 * (0.5 - abs(adj - 0.5))) {
            tex = uBurnCol1;
        } else {
            tex = uBurnCol2;
        }
    }

    float alpha = (res > adj) ? tex.a : 0.0;
    gl_FragColor = vec4(tex.rgb, alpha);
}
