// JAGE's watertight replacement of Jolt 5.6.0's Jolt/Geometry/RayTriangle.h, found first on the include path (manual 35).
#pragma once

JPH_NAMESPACE_BEGIN

static_assert(JPH_VERSION_MAJOR == 5 && JPH_VERSION_MINOR == 6 && JPH_VERSION_PATCH == 0, "derive engine/physics/jolt's replacement again against this Jolt's Jolt/Geometry/RayTriangle.h");

namespace JageWatertight {

// The ray's projection: its largest axis kz, the other two kx and ky, and the shear that makes it run along kz.
struct Projection {
	uint kx, ky, kz;
	float sx, sy, sz;
};

JPH_INLINE bool sProject(Vec3Arg inDirection, Projection &outP)
{
	const float ax = abs(inDirection.GetX()), ay = abs(inDirection.GetY()), az = abs(inDirection.GetZ());
	const uint kz = ax >= ay ? (ax >= az ? 0 : 2) : (ay >= az ? 1 : 2);
	const float dz = inDirection[kz];
	if (!(abs(dz) > 0.0f))
		return false;
	outP.kz = kz;
	outP.kx = kz == 2 ? 0 : kz + 1;
	outP.ky = outP.kx == 2 ? 0 : outP.kx + 1;
	outP.sz = 1.0f / dz;
	outP.sx = inDirection[outP.kx] * outP.sz;
	outP.sy = inDirection[outP.ky] * outP.sz;
	return true;
}

// An edge whose line passes exactly through the ray counts for the one triangle that holds it as a top or left edge.
JPH_INLINE bool sInside(double inEdge, double inSign, double inFromX, double inFromY, double inToX, double inToY)
{
	if (inEdge != 0.0)
		return inEdge * inSign > 0.0;
	const double ex = inSign * (inToX - inFromX), ey = inSign * (inToY - inFromY);
	return ey > 0.0 || (ey == 0.0 && ex > 0.0);
}

// Edge functions of exact sign: float products are exact in double, so neighbours see one value with opposite signs.
JPH_INLINE float sHit(const Projection &inP, Vec3Arg inOrigin, Vec3Arg inV0, Vec3Arg inV1, Vec3Arg inV2)
{
	const Vec3 a = inV0 - inOrigin, b = inV1 - inOrigin, c = inV2 - inOrigin;
	const double ax = a[inP.kx] - inP.sx * a[inP.kz], ay = a[inP.ky] - inP.sy * a[inP.kz];
	const double bx = b[inP.kx] - inP.sx * b[inP.kz], by = b[inP.ky] - inP.sy * b[inP.kz];
	const double cx = c[inP.kx] - inP.sx * c[inP.kz], cy = c[inP.ky] - inP.sy * c[inP.kz];
	const double u = cx * by - cy * bx;
	const double v = ax * cy - ay * cx;
	const double w = bx * ay - by * ax;
	const double det = u + v + w;
	if (!(det != 0.0))
		return FLT_MAX;
	const double sign = det > 0.0 ? 1.0 : -1.0;
	if (!sInside(u, sign, bx, by, cx, cy) || !sInside(v, sign, cx, cy, ax, ay) || !sInside(w, sign, ax, ay, bx, by))
		return FLT_MAX;
	const double t = (u * double(inP.sz * a[inP.kz]) + v * double(inP.sz * b[inP.kz]) + w * double(inP.sz * c[inP.kz])) / det;
	return t >= 0.0 && t < double(FLT_MAX) ? float(t) : FLT_MAX;
}

} // JageWatertight

/// Intersect ray with triangle, returns the fraction along inDirection or FLT_MAX if no hit; watertight across shared edges and vertices
JPH_INLINE float RayTriangle(Vec3Arg inOrigin, Vec3Arg inDirection, Vec3Arg inV0, Vec3Arg inV1, Vec3Arg inV2)
{
	JageWatertight::Projection p;
	if (!JageWatertight::sProject(inDirection, p))
		return FLT_MAX;
	return JageWatertight::sHit(p, inOrigin, inV0, inV1, inV2);
}

/// Intersect ray with 4 triangles in SOA format, each as RayTriangle does, FLT_MAX where there is no hit
JPH_INLINE Vec4 RayTriangle4(Vec3Arg inOrigin, Vec3Arg inDirection, Vec4Arg inV0X, Vec4Arg inV0Y, Vec4Arg inV0Z, Vec4Arg inV1X, Vec4Arg inV1Y, Vec4Arg inV1Z, Vec4Arg inV2X, Vec4Arg inV2Y, Vec4Arg inV2Z)
{
	JageWatertight::Projection p;
	if (!JageWatertight::sProject(inDirection, p))
		return Vec4::sReplicate(FLT_MAX);
	Vec4 out;
	for (uint i = 0; i < 4; ++i)
		out[i] = JageWatertight::sHit(p, inOrigin, Vec3(inV0X[i], inV0Y[i], inV0Z[i]), Vec3(inV1X[i], inV1Y[i], inV1Z[i]), Vec3(inV2X[i], inV2Y[i], inV2Z[i]));
	return out;
}

JPH_NAMESPACE_END
