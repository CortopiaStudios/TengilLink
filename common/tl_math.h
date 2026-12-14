// Small pose math on OpenXR types. C and C++.

#ifndef TL_MATH_H
#define TL_MATH_H

#include <math.h>
#include <openxr/openxr.h>

static inline XrVector3f tl_v3(float x, float y, float z) { XrVector3f v; v.x = x; v.y = y; v.z = z; return v; }
static inline XrVector3f tl_v3_add(XrVector3f a, XrVector3f b) { return tl_v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline XrVector3f tl_v3_scale(XrVector3f a, float s) { return tl_v3(a.x * s, a.y * s, a.z * s); }
static inline XrVector3f tl_v3_cross(XrVector3f a, XrVector3f b) { return tl_v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static inline float tl_v3_len(XrVector3f a) { return sqrtf(a.x * a.x + a.y * a.y + a.z * a.z); }

static inline XrQuaternionf tl_quat(float x, float y, float z, float w) { XrQuaternionf q; q.x = x; q.y = y; q.z = z; q.w = w; return q; }
static inline XrQuaternionf tl_quat_identity(void) { return tl_quat(0, 0, 0, 1); }
static inline XrQuaternionf tl_quat_conj(XrQuaternionf q) { return tl_quat(-q.x, -q.y, -q.z, q.w); }

static inline XrQuaternionf tl_quat_mul(XrQuaternionf a, XrQuaternionf b)
{
    return tl_quat(a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                   a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                   a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                   a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z);
}

static inline XrQuaternionf tl_quat_normalize(XrQuaternionf q)
{
    float n = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-8f) return tl_quat_identity();
    return tl_quat(q.x / n, q.y / n, q.z / n, q.w / n);
}

static inline XrVector3f tl_quat_rotate(XrQuaternionf q, XrVector3f v)
{
    XrVector3f u = tl_v3(q.x, q.y, q.z);
    XrVector3f t = tl_v3_scale(tl_v3_cross(u, v), 2.0f);
    return tl_v3_add(tl_v3_add(v, tl_v3_scale(t, q.w)), tl_v3_cross(u, t));
}

// Rotation by angular velocity w (rad/s, world frame) over dt seconds.
static inline XrQuaternionf tl_quat_from_ang_vel(XrVector3f w, float dt)
{
    float speed = tl_v3_len(w);
    float angle = speed * dt;
    if (angle < 1e-6f) return tl_quat_identity();
    float s = sinf(angle * 0.5f) / speed;
    return tl_quat(w.x * s, w.y * s, w.z * s, cosf(angle * 0.5f));
}

static inline XrPosef tl_pose(XrQuaternionf q, XrVector3f p) { XrPosef r; r.orientation = q; r.position = p; return r; }
static inline XrPosef tl_pose_identity(void) { return tl_pose(tl_quat_identity(), tl_v3(0, 0, 0)); }

// a * b: b expressed in a's frame, result in a's parent frame.
static inline XrPosef tl_pose_mul(XrPosef a, XrPosef b)
{
    return tl_pose(tl_quat_normalize(tl_quat_mul(a.orientation, b.orientation)),
                   tl_v3_add(a.position, tl_quat_rotate(a.orientation, b.position)));
}

static inline XrPosef tl_pose_inv(XrPosef a)
{
    XrQuaternionf qi = tl_quat_conj(a.orientation);
    return tl_pose(qi, tl_v3_scale(tl_quat_rotate(qi, a.position), -1.0f));
}

// Constant-velocity extrapolation by dt seconds.
static inline XrPosef tl_pose_extrapolate(XrPosef p, XrVector3f lin_vel, XrVector3f ang_vel, float dt)
{
    XrQuaternionf dq = tl_quat_from_ang_vel(ang_vel, dt);
    return tl_pose(tl_quat_normalize(tl_quat_mul(dq, p.orientation)), tl_v3_add(p.position, tl_v3_scale(lin_vel, dt)));
}

#endif
