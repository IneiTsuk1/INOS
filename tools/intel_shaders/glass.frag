#version 300 es
precision highp float;
/* p is the pixel's place on the glass. c[0]: from there to its place in the cells (times xy, plus zw), at
   most c[1]. c[2]: the tint. c[3]: the light. c[4]: width, height, radius, 2 / height. The last part is
   canvas_round_cover (user/lib/ui/canvas.c): how much of the pixel is inside the round corners. */
uniform vec4 c[5];
uniform sampler2D s;
in vec2 p;
out vec4 o;
void main() {
    vec3 t = textureLod(s, min(p * c[0].xy + c[0].zw, c[1].xy), 0.0).xyz;
    t = mix(t, c[2].xyz, c[2].w);
    t = mix(t, c[3].xyz, max(1.0 - p.y * c[4].w, 0.0) * c[3].w);
    vec2 q = max(c[4].zz - min(c[4].xy - p, p), 0.0);
    o = vec4(t, clamp(c[4].z - sqrt(dot(q, q)) + 0.5, 0.0, 1.0));
}
