#version 450
// One triangle from the vertex index: (-0.5,0.5) (0.5,0.5) (0,-0.5) in clip space, so the picture's centre is inside it.
layout(location = 0) out vec3 col;
void main() {
    vec2 pos[3] = vec2[](vec2(-0.5, 0.5), vec2(0.5, 0.5), vec2(0.0, -0.5));
    gl_Position = vec4(pos[gl_VertexIndex], 0.0, 1.0);
    col = vec3(1.0, 0.0, 0.0);
}
