/* VitaRenderDX: Standard D3DX9 vector, quaternion, and matrix math HLE implementation. */
#include "vren_dx_d3dx9.h"

#include <math.h>
#include <string.h>

static inline float argFloat(int i) {
    union { uint32_t u; float f; } v = { A32(i) };
    return v.f;
}

static inline void matIdent(float m[16]) {
    memset(m, 0, 64);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void x_D3DXVec2Normalize(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *v = (const float *)APTR(1);
    if (o && v) {
        float l = sqrtf(v[0] * v[0] + v[1] * v[1]);
        if (l > 1e-20f) { o[0] = v[0] / l; o[1] = v[1] / l; }
        else { o[0] = o[1] = 0.0f; }
    }
    RET(ova, 2);
}

static void x_D3DXVec3Normalize(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *v = (const float *)APTR(1);
    if (o && v) {
        float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l > 1e-20f) { o[0] = v[0] / l; o[1] = v[1] / l; o[2] = v[2] / l; }
        else { o[0] = o[1] = o[2] = 0.0f; }
    }
    RET(ova, 2);
}

static void x_D3DXVec4Normalize(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *v = (const float *)APTR(1);
    if (o && v) {
        float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3]);
        if (l > 1e-20f) { o[0] = v[0] / l; o[1] = v[1] / l; o[2] = v[2] / l; o[3] = v[3] / l; }
        else { o[0] = o[1] = o[2] = o[3] = 0.0f; }
    }
    RET(ova, 2);
}

static void x_D3DXVec3Transform(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *v = (const float *)APTR(1);
    const float *m = (const float *)APTR(2);
    if (o && v && m) {
        float r[4];
        r[0] = v[0] * m[0] + v[1] * m[4] + v[2] * m[8]  + m[12];
        r[1] = v[0] * m[1] + v[1] * m[5] + v[2] * m[9]  + m[13];
        r[2] = v[0] * m[2] + v[1] * m[6] + v[2] * m[10] + m[14];
        r[3] = v[0] * m[3] + v[1] * m[7] + v[2] * m[11] + m[15];
        memcpy(o, r, 16);
    }
    RET(ova, 3);
}

static void x_D3DXVec3TransformNormal(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *v = (const float *)APTR(1);
    const float *m = (const float *)APTR(2);
    if (o && v && m) {
        float r[3];
        r[0] = v[0] * m[0] + v[1] * m[4] + v[2] * m[8];
        r[1] = v[0] * m[1] + v[1] * m[5] + v[2] * m[9];
        r[2] = v[0] * m[2] + v[1] * m[6] + v[2] * m[10];
        memcpy(o, r, 12);
    }
    RET(ova, 3);
}

static void x_D3DXVec3TransformCoord(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *v = (const float *)APTR(1);
    const float *m = (const float *)APTR(2);
    if (o && v && m) {
        float x = v[0] * m[0] + v[1] * m[4] + v[2] * m[8]  + m[12];
        float y = v[0] * m[1] + v[1] * m[5] + v[2] * m[9]  + m[13];
        float z = v[0] * m[2] + v[1] * m[6] + v[2] * m[10] + m[14];
        float w = v[0] * m[3] + v[1] * m[7] + v[2] * m[11] + m[15];
        float rw = (fabsf(w) > 1e-20f) ? (1.0f / w) : 1.0f;
        o[0] = x * rw; o[1] = y * rw; o[2] = z * rw;
    }
    RET(ova, 3);
}

static void x_D3DXVec4Transform(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *v = (const float *)APTR(1);
    const float *m = (const float *)APTR(2);
    if (o && v && m) {
        float r[4];
        for (int j = 0; j < 4; ++j)
            r[j] = v[0] * m[0 + j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
        memcpy(o, r, 16);
    }
    RET(ova, 3);
}

static void x_D3DXQuaternionNormalize(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *q = (const float *)APTR(1);
    if (o && q) {
        float l = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (l > 1e-20f) { for (int i = 0; i < 4; ++i) o[i] = q[i] / l; }
        else { o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f; }
    }
    RET(ova, 2);
}

static void x_D3DXQuaternionMultiply(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *a = (const float *)APTR(1);
    const float *b = (const float *)APTR(2);
    if (o && a && b) {
        float r[4];
        r[0] = b[3] * a[0] + b[0] * a[3] + b[1] * a[2] - b[2] * a[1];
        r[1] = b[3] * a[1] - b[0] * a[2] + b[1] * a[3] + b[2] * a[0];
        r[2] = b[3] * a[2] + b[0] * a[1] - b[1] * a[0] + b[2] * a[3];
        r[3] = b[3] * a[3] - b[0] * a[0] - b[1] * a[1] - b[2] * a[2];
        memcpy(o, r, 16);
    }
    RET(ova, 3);
}

static void x_D3DXQuaternionSlerp(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *q1 = (const float *)APTR(1);
    const float *q2 = (const float *)APTR(2);
    float t = argFloat(3);
    if (o && q1 && q2) {
        float dot = q1[0] * q2[0] + q1[1] * q2[1] + q1[2] * q2[2] + q1[3] * q2[3];
        float sgn = 1.0f;
        if (dot < 0.0f) { dot = -dot; sgn = -1.0f; }
        float s0, s1;
        if (dot > 0.9995f) {
            s0 = 1.0f - t;
            s1 = t * sgn;
        } else {
            float th  = acosf(dot > 1.0f ? 1.0f : dot);
            float sth = sinf(th);
            s0 = sinf((1.0f - t) * th) / sth;
            s1 = sinf(t * th) / sth * sgn;
        }
        for (int i = 0; i < 4; ++i) o[i] = s0 * q1[i] + s1 * q2[i];
    }
    RET(ova, 4);
}

static void x_D3DXQuaternionRotationYawPitchRoll(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    if (o) {
        float hy = argFloat(1) * 0.5f, hp = argFloat(2) * 0.5f, hr = argFloat(3) * 0.5f;
        float cy = cosf(hy), sy = sinf(hy), cp = cosf(hp), sp = sinf(hp), cr = cosf(hr), sr = sinf(hr);
        o[0] = cy * sp * cr + sy * cp * sr;
        o[1] = sy * cp * cr - cy * sp * sr;
        o[2] = cy * cp * sr - sy * sp * cr;
        o[3] = cy * cp * cr + sy * sp * sr;
    }
    RET(ova, 4);
}

static void x_D3DXMatrixMultiply(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *a = (const float *)APTR(1);
    const float *b = (const float *)APTR(2);
    if (o && a && b) {
        float r[16];
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                r[i * 4 + j] = a[i * 4 + 0] * b[0 + j] + a[i * 4 + 1] * b[4 + j]
                             + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
        memcpy(o, r, 64);
    }
    RET(ova, 3);
}

static void x_D3DXMatrixInverse(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    float *pdet = (float *)APTR(1);
    const float *m = (const float *)APTR(2);
    if (!o || !m) RET(0, 3);
    float inv[16];
    inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    inv[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    inv[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
    inv[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    inv[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    inv[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];
    float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (pdet) *pdet = det;
    if (fabsf(det) < 1e-20f) RET(0, 3);
    float rdet = 1.0f / det;
    for (int i = 0; i < 16; ++i) o[i] = inv[i] * rdet;
    RET(ova, 3);
}

static void x_D3DXMatrixTranspose(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *m = (const float *)APTR(1);
    if (o && m) {
        float r[16];
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                r[i * 4 + j] = m[j * 4 + i];
        memcpy(o, r, 64);
    }
    RET(ova, 2);
}

static void x_D3DXMatrixScaling(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    if (o) { matIdent(o); o[0] = argFloat(1); o[5] = argFloat(2); o[10] = argFloat(3); }
    RET(ova, 4);
}

static void x_D3DXMatrixTranslation(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    if (o) { matIdent(o); o[12] = argFloat(1); o[13] = argFloat(2); o[14] = argFloat(3); }
    RET(ova, 4);
}

static void x_D3DXMatrixRotationX(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    if (o) { float a = argFloat(1), c = cosf(a), s = sinf(a); matIdent(o); o[5] = c; o[6] = s; o[9] = -s; o[10] = c; }
    RET(ova, 2);
}

static void x_D3DXMatrixRotationY(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    if (o) { float a = argFloat(1), c = cosf(a), s = sinf(a); matIdent(o); o[0] = c; o[2] = -s; o[8] = s; o[10] = c; }
    RET(ova, 2);
}

static void x_D3DXMatrixRotationZ(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    if (o) { float a = argFloat(1), c = cosf(a), s = sinf(a); matIdent(o); o[0] = c; o[1] = s; o[4] = -s; o[5] = c; }
    RET(ova, 2);
}

static void x_D3DXMatrixRotationAxis(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *v = (const float *)APTR(1);
    float a = argFloat(2);
    if (o && v) {
        float x = v[0], y = v[1], z = v[2];
        float l = sqrtf(x * x + y * y + z * z);
        if (l > 1e-20f) { x /= l; y /= l; z /= l; }
        float c = cosf(a), s = sinf(a), t = 1.0f - c;
        matIdent(o);
        o[0] = t*x*x + c;     o[1] = t*x*y + s*z; o[2]  = t*x*z - s*y;
        o[4] = t*x*y - s*z;   o[5] = t*y*y + c;   o[6]  = t*y*z + s*x;
        o[8] = t*x*z + s*y;   o[9] = t*y*z - s*x; o[10] = t*z*z + c;
    }
    RET(ova, 3);
}

static void x_D3DXMatrixRotationYawPitchRoll(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    if (o) {
        float y = argFloat(1), p = argFloat(2), r = argFloat(3);
        float cy = cosf(y), sy = sinf(y), cp = cosf(p), sp = sinf(p), cr = cosf(r), sr = sinf(r);
        matIdent(o);
        o[0] = cr*cy + sr*sp*sy;  o[1] = sr*cp; o[2]  = -cr*sy + sr*sp*cy;
        o[4] = -sr*cy + cr*sp*sy; o[5] = cr*cp; o[6]  = sr*sy + cr*sp*cy;
        o[8] = cp*sy;             o[9] = -sp;   o[10] = cp*cy;
    }
    RET(ova, 4);
}

static void x_D3DXMatrixRotationQuaternion(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *q = (const float *)APTR(1);
    if (o && q) {
        float x = q[0], y = q[1], z = q[2], w = q[3];
        matIdent(o);
        o[0] = 1 - 2*(y*y + z*z); o[1] = 2*(x*y + w*z);     o[2]  = 2*(x*z - w*y);
        o[4] = 2*(x*y - w*z);     o[5] = 1 - 2*(x*x + z*z); o[6]  = 2*(y*z + w*x);
        o[8] = 2*(x*z + w*y);     o[9] = 2*(y*z - w*x);     o[10] = 1 - 2*(x*x + y*y);
    }
    RET(ova, 2);
}

static void lookAtCommon(float *o, const float *eye, const float *at, const float *up, int rh) {
    float zx = rh ? (eye[0] - at[0]) : (at[0] - eye[0]);
    float zy = rh ? (eye[1] - at[1]) : (at[1] - eye[1]);
    float zz = rh ? (eye[2] - at[2]) : (at[2] - eye[2]);
    float zl = sqrtf(zx*zx + zy*zy + zz*zz);
    if (zl > 1e-20f) { zx /= zl; zy /= zl; zz /= zl; }
    float xx = up[1]*zz - up[2]*zy, xy = up[2]*zx - up[0]*zz, xz = up[0]*zy - up[1]*zx;
    float xl = sqrtf(xx*xx + xy*xy + xz*xz);
    if (xl > 1e-20f) { xx /= xl; xy /= xl; xz /= xl; }
    float yx = zy*xz - zz*xy, yy = zz*xx - zx*xz, yz = zx*xy - zy*xx;
    o[0] = xx; o[1] = yx; o[2] = zx; o[3] = 0.0f;
    o[4] = xy; o[5] = yy; o[6] = zy; o[7] = 0.0f;
    o[8] = xz; o[9] = yz; o[10] = zz; o[11] = 0.0f;
    o[12] = -(xx*eye[0] + xy*eye[1] + xz*eye[2]);
    o[13] = -(yx*eye[0] + yy*eye[1] + yz*eye[2]);
    o[14] = -(zx*eye[0] + zy*eye[1] + zz*eye[2]);
    o[15] = 1.0f;
}

static void x_D3DXMatrixLookAtLH(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *eye = (const float *)APTR(1), *at = (const float *)APTR(2), *up = (const float *)APTR(3);
    if (o && eye && at && up) lookAtCommon(o, eye, at, up, 0);
    RET(ova, 4);
}

static void x_D3DXMatrixLookAtRH(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    const float *eye = (const float *)APTR(1), *at = (const float *)APTR(2), *up = (const float *)APTR(3);
    if (o && eye && at && up) lookAtCommon(o, eye, at, up, 1);
    RET(ova, 4);
}

static void x_D3DXMatrixPerspectiveFovLH(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    float fovy = argFloat(1), aspect = argFloat(2), zn = argFloat(3), zf = argFloat(4);
    if (o) {
        memset(o, 0, 64);
        float ys = 1.0f / tanf(fovy * 0.5f);
        o[0]  = ys / aspect;
        o[5]  = ys;
        o[10] = zf / (zf - zn);
        o[11] = 1.0f;
        o[14] = (-zn * zf) / (zf - zn);
    }
    RET(ova, 5);
}

static void x_D3DXMatrixPerspectiveFovRH(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    float fovy = argFloat(1), aspect = argFloat(2), zn = argFloat(3), zf = argFloat(4);
    if (o) {
        memset(o, 0, 64);
        float ys = 1.0f / tanf(fovy * 0.5f);
        o[0]  = ys / aspect;
        o[5]  = ys;
        o[10] = zf / (zn - zf);
        o[11] = -1.0f;
        o[14] = (zn * zf) / (zn - zf);
    }
    RET(ova, 5);
}

static void x_D3DXMatrixOrthoLH(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    float w = argFloat(1), h = argFloat(2), zn = argFloat(3), zf = argFloat(4);
    if (o) {
        memset(o, 0, 64);
        o[0]  = 2.0f / w;
        o[5]  = 2.0f / h;
        o[10] = 1.0f / (zf - zn);
        o[14] = zn / (zn - zf);
        o[15] = 1.0f;
    }
    RET(ova, 5);
}

static void x_D3DXMatrixOrthoRH(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    float w = argFloat(1), h = argFloat(2), zn = argFloat(3), zf = argFloat(4);
    if (o) {
        memset(o, 0, 64);
        o[0]  = 2.0f / w;
        o[5]  = 2.0f / h;
        o[10] = 1.0f / (zn - zf);
        o[14] = zn / (zn - zf);
        o[15] = 1.0f;
    }
    RET(ova, 5);
}

static void x_D3DXMatrixOrthoOffCenterLH(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    float l = argFloat(1), r = argFloat(2), b = argFloat(3), t = argFloat(4), zn = argFloat(5), zf = argFloat(6);
    if (o) {
        memset(o, 0, 64);
        o[0]  = 2.0f / (r - l);
        o[5]  = 2.0f / (t - b);
        o[10] = 1.0f / (zf - zn);
        o[12] = (l + r) / (l - r);
        o[13] = (t + b) / (b - t);
        o[14] = zn / (zn - zf);
        o[15] = 1.0f;
    }
    RET(ova, 7);
}

static void x_D3DXMatrixOrthoOffCenterRH(void) {
    uint32_t ova = A32(0);
    float *o = (float *)APTR(0);
    float l = argFloat(1), r = argFloat(2), b = argFloat(3), t = argFloat(4), zn = argFloat(5), zf = argFloat(6);
    if (o) {
        memset(o, 0, 64);
        o[0]  = 2.0f / (r - l);
        o[5]  = 2.0f / (t - b);
        o[10] = 1.0f / (zn - zf);
        o[12] = (l + r) / (l - r);
        o[13] = (t + b) / (b - t);
        o[14] = zn / (zn - zf);
        o[15] = 1.0f;
    }
    RET(ova, 7);
}

const win32hle_shim vren_dx_d3dx9_math_shims[] = {
    { "D3DXVec2Normalize",                x_D3DXVec2Normalize },
    { "D3DXVec3Normalize",                x_D3DXVec3Normalize },
    { "D3DXVec4Normalize",                x_D3DXVec4Normalize },
    { "D3DXVec3Transform",                x_D3DXVec3Transform },
    { "D3DXVec3TransformNormal",          x_D3DXVec3TransformNormal },
    { "D3DXVec3TransformCoord",           x_D3DXVec3TransformCoord },
    { "D3DXVec4Transform",                x_D3DXVec4Transform },
    { "D3DXQuaternionNormalize",          x_D3DXQuaternionNormalize },
    { "D3DXQuaternionMultiply",           x_D3DXQuaternionMultiply },
    { "D3DXQuaternionSlerp",              x_D3DXQuaternionSlerp },
    { "D3DXQuaternionRotationYawPitchRoll", x_D3DXQuaternionRotationYawPitchRoll },
    { "D3DXMatrixMultiply",               x_D3DXMatrixMultiply },
    { "D3DXMatrixInverse",                x_D3DXMatrixInverse },
    { "D3DXMatrixTranspose",              x_D3DXMatrixTranspose },
    { "D3DXMatrixScaling",                x_D3DXMatrixScaling },
    { "D3DXMatrixTranslation",            x_D3DXMatrixTranslation },
    { "D3DXMatrixRotationX",              x_D3DXMatrixRotationX },
    { "D3DXMatrixRotationY",              x_D3DXMatrixRotationY },
    { "D3DXMatrixRotationZ",              x_D3DXMatrixRotationZ },
    { "D3DXMatrixRotationAxis",           x_D3DXMatrixRotationAxis },
    { "D3DXMatrixRotationYawPitchRoll",   x_D3DXMatrixRotationYawPitchRoll },
    { "D3DXMatrixRotationQuaternion",     x_D3DXMatrixRotationQuaternion },
    { "D3DXMatrixLookAtLH",               x_D3DXMatrixLookAtLH },
    { "D3DXMatrixLookAtRH",               x_D3DXMatrixLookAtRH },
    { "D3DXMatrixPerspectiveFovLH",       x_D3DXMatrixPerspectiveFovLH },
    { "D3DXMatrixPerspectiveFovRH",       x_D3DXMatrixPerspectiveFovRH },
    { "D3DXMatrixOrthoLH",                x_D3DXMatrixOrthoLH },
    { "D3DXMatrixOrthoRH",                x_D3DXMatrixOrthoRH },
    { "D3DXMatrixOrthoOffCenterLH",       x_D3DXMatrixOrthoOffCenterLH },
    { "D3DXMatrixOrthoOffCenterRH",       x_D3DXMatrixOrthoOffCenterRH },
    { NULL, NULL }
};
