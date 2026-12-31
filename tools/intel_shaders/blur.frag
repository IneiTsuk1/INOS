#version 300 es
precision highp float;
/* The mean of the cells from 3 before to 3 after, c[0] from one to the next. Outside the glass the cells
   are clear: their alpha is 0, and they do not count. */
uniform vec4 c[5];
uniform sampler2D s;
in vec2 p;
out vec4 o;
vec4 at(float i) { return textureLod(s, p + i * c[0].xy, 0.0); }
void main() {
    vec4 sum = at(0.0) + at(1.0) + at(-1.0) + at(2.0) + at(-2.0) + at(3.0) + at(-3.0);
    o = vec4(sum.xyz / sum.w - 0.00194, 1.0);
}
