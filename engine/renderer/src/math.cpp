// source: li2023, ahrs-shepperd, shoemake1985, rutgers-gershgorin, gribb2001, own, manual 15 "Camera math"
#include "jage/renderer/math.hpp"

namespace jage::renderer {

double halton(std::uint32_t i, std::uint32_t base) noexcept {
    double f = 1, r = 0;
    while (i > 0) { f /= base; r += f * (i % base); i /= base; }
    return r;
}

schema::Quat rotation_of(const Mat4& w) noexcept {
    float c[3][3];
    for (int col = 0; col < 3; ++col) {
        const float l = std::sqrt(w.at(0, col) * w.at(0, col) + w.at(1, col) * w.at(1, col) + w.at(2, col) * w.at(2, col));
        for (int row = 0; row < 3; ++row) c[row][col] = l > 0 ? w.at(row, col) / l : (row == col ? 1.0f : 0.0f);
    }
    // Shepperd's method on the rotation matrix m[row][col]
    schema::Quat q;
    const float trace = c[0][0] + c[1][1] + c[2][2];
    if (trace > 0) {
        const float s = std::sqrt(trace + 1.0f) * 2;
        q.w = 0.25f * s; q.x = (c[2][1] - c[1][2]) / s; q.y = (c[0][2] - c[2][0]) / s; q.z = (c[1][0] - c[0][1]) / s;
    } else if (c[0][0] > c[1][1] && c[0][0] > c[2][2]) {
        const float s = std::sqrt(1.0f + c[0][0] - c[1][1] - c[2][2]) * 2;
        q.w = (c[2][1] - c[1][2]) / s; q.x = 0.25f * s; q.y = (c[0][1] + c[1][0]) / s; q.z = (c[0][2] + c[2][0]) / s;
    } else if (c[1][1] > c[2][2]) {
        const float s = std::sqrt(1.0f + c[1][1] - c[0][0] - c[2][2]) * 2;
        q.w = (c[0][2] - c[2][0]) / s; q.x = (c[0][1] + c[1][0]) / s; q.y = 0.25f * s; q.z = (c[1][2] + c[2][1]) / s;
    } else {
        const float s = std::sqrt(1.0f + c[2][2] - c[0][0] - c[1][1]) * 2;
        q.w = (c[1][0] - c[0][1]) / s; q.x = (c[0][2] + c[2][0]) / s; q.y = (c[1][2] + c[2][1]) / s; q.z = 0.25f * s;
    }
    const float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (l > 0) { q.x /= l; q.y /= l; q.z /= l; q.w /= l; }
    if (q.w < 0) { q.x = -q.x; q.y = -q.y; q.z = -q.z; q.w = -q.w; }  // one sign for one rotation: deterministic records
    return q;
}

// a unit quaternion's rotation matrix applied to v, grouped as common.slang's rotate_by_quat (Shoemake 1985)
schema::Vec3 rotate(const schema::Quat& q, const schema::Vec3& v) noexcept {
    const float tx = q.x * 2.0f, ty = q.y * 2.0f, tz = q.z * 2.0f;
    const float xx = q.x * tx, yy = q.y * ty, zz = q.z * tz;
    const float xy = q.x * ty, xz = q.x * tz, yz = q.y * tz;
    const float wx = q.w * tx, wy = q.w * ty, wz = q.w * tz;
    const float m00 = 1.0f - (yy + zz), m01 = xy - wz, m02 = xz + wy;
    const float m10 = xy + wz, m11 = 1.0f - (xx + zz), m12 = yz - wx;
    const float m20 = xz - wy, m21 = yz + wx, m22 = 1.0f - (xx + yy);
    return {m00 * v.x + m01 * v.y + m02 * v.z, m10 * v.x + m11 * v.y + m12 * v.z, m20 * v.x + m21 * v.y + m22 * v.z};
}

float max_scale(const Mat4& w) noexcept {
    // Gershgorin's bound on the largest eigenvalue of the basis columns' Gram matrix
    float bound = 0;
    for (int i = 0; i < 3; ++i) {
        float row = 0;
        for (int j = 0; j < 3; ++j) row += std::fabs(w.at(0, i) * w.at(0, j) + w.at(1, i) * w.at(1, j) + w.at(2, i) * w.at(2, j));
        bound = std::max(bound, row);
    }
    return std::sqrt(bound);
}

Frustum Frustum::from(const Mat4& vp) noexcept {
    Frustum f;
    auto row = [&](int r, float* out) { for (int c = 0; c < 4; ++c) out[c] = vp.at(r, c); };
    float r0[4], r1[4], r2[4], r3[4];
    row(0, r0); row(1, r1); row(2, r2); row(3, r3);
    for (int i = 0; i < 4; ++i) { f.planes[0][i] = r3[i] + r0[i]; f.planes[1][i] = r3[i] - r0[i]; f.planes[2][i] = r3[i] + r1[i]; f.planes[3][i] = r3[i] - r1[i]; f.planes[4][i] = r2[i]; f.planes[5][i] = r3[i] - r2[i]; }
    for (float* p : f.planes) { const float l = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]); if (l > 0) for (int i = 0; i < 4; ++i) p[i] /= l; }
    return f;
}

}  // namespace jage::renderer
