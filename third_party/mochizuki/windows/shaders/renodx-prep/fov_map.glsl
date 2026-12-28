// DLSSNR-AMD (NRSpatialCompression, peripheral compression): the packed layout's mapping for the GLSL programs - the
// same arithmetic as ../renodx/fov_map.hlsli (read its description). The including program declares `vec4 fov[6]`
// (FovA..FovF there) in its push constants as NR_FOV_PUSH and includes this after them.
#define NR_FOV_PUSH vec4 fov[6];

float fov_pack_radius(float r, float c, float w, float k) {
    if (w >= 1.0 || c >= 1.0 || r <= c) return r;
    if (r > 1.0) return w + (r - 1.0) * (k * k);
    const float t = (r - c) / (1.0 - c);
    return c + (w - c) * t / (k + (1.0 - k) * t);
}

float fov_unpack_radius(float r, float c, float w, float k) {
    if (w >= 1.0 || c >= 1.0 || r <= c) return r;
    if (r > w) return 1.0 + (r - w) / (k * k);
    const float y = (r - c) / (w - c);
    const float t = k * y / (1.0 - (1.0 - k) * y);
    return c + (1.0 - c) * t;
}

// one axis a (0 x, 1 y); A..F = fov[0..5]
float fov_to_net1(vec4 A, vec4 B, vec4 C, vec4 D, vec4 E, vec4 F, float x, int a) {
    const float d = x - A[a];
    const bool pos = d >= 0.0;
    const float span = pos ? B[2 + a] : B[a];
    const float r = fov_pack_radius(abs(d) / span, pos ? C[2 + a] : C[a], pos ? D[2 + a] : D[a], pos ? E[2 + a] : E[a]);
    return A[2 + a] + (pos ? 1.0 : -1.0) * F[a] * span * r;
}

float fov_to_frame1(vec4 A, vec4 B, vec4 C, vec4 D, vec4 E, vec4 F, float u, int a) {
    const float d = u - A[2 + a];
    const bool pos = d >= 0.0;
    const float span = pos ? B[2 + a] : B[a];
    const float r = fov_unpack_radius(abs(d) / (F[a] * span), pos ? C[2 + a] : C[a], pos ? D[2 + a] : D[a],
                                      pos ? E[2 + a] : E[a]);
    return A[a] + (pos ? 1.0 : -1.0) * span * r;
}

// frame pixels -> network pixels; network pixels -> frame pixels (continuous: edges at integers)
#define FOV_TO_NET(p) vec2(fov_to_net1(pc.fov[0], pc.fov[1], pc.fov[2], pc.fov[3], pc.fov[4], pc.fov[5], (p).x, 0), \
                           fov_to_net1(pc.fov[0], pc.fov[1], pc.fov[2], pc.fov[3], pc.fov[4], pc.fov[5], (p).y, 1))
#define FOV_TO_FRAME(u) vec2(fov_to_frame1(pc.fov[0], pc.fov[1], pc.fov[2], pc.fov[3], pc.fov[4], pc.fov[5], (u).x, 0), \
                             fov_to_frame1(pc.fov[0], pc.fov[1], pc.fov[2], pc.fov[3], pc.fov[4], pc.fov[5], (u).y, 1))
