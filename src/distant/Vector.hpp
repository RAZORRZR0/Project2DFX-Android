#pragma once
// The CVector the PC Project2DFX traffic and mesh headers are written against (from plugin-sdk's CVector, which
// matches the game's)
#include <cmath>

struct CVector
{
    float x, y, z;
    CVector() : x(0), y(0), z(0) {}
    CVector(float x, float y, float z) : x(x), y(y), z(z) {}
    float MagnitudeSqr() const { return x * x + y * y + z * z; }
    float Magnitude() const { return std::sqrt(MagnitudeSqr()); }
    float MagnitudeSqr2D() const { return x * x + y * y; }
    float Magnitude2D() const { return std::sqrt(MagnitudeSqr2D()); }
    void Normalise()
    {
        const float l = Magnitude();
        if (l > 0.0f) { x /= l; y /= l; z /= l; }
        else x = 1.0f;
    }
    CVector operator+(const CVector& o) const { return { x + o.x, y + o.y, z + o.z }; }
    CVector operator-(const CVector& o) const { return { x - o.x, y - o.y, z - o.z }; }
    CVector operator-() const { return { -x, -y, -z }; }
    CVector operator*(float k) const { return { x * k, y * k, z * k }; }
    CVector operator/(float k) const { return { x / k, y / k, z / k }; }
    CVector& operator+=(const CVector& o) { x += o.x; y += o.y; z += o.z; return *this; }
    CVector& operator-=(const CVector& o) { x -= o.x; y -= o.y; z -= o.z; return *this; }
    CVector& operator*=(float k) { x *= k; y *= k; z *= k; return *this; }
};
inline CVector operator*(float k, const CVector& v) { return v * k; }
inline float DotProduct(const CVector& a, const CVector& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline CVector CrossProduct(const CVector& a, const CVector& b)
{
    return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
}

struct CVector2D
{
    float x, y;
    CVector2D() : x(0), y(0) {}
    CVector2D(float x, float y) : x(x), y(y) {}
};
