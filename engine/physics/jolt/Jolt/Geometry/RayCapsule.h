// JAGE's replacement of Jolt 5.6.0's Jolt/Geometry/RayCapsule.h, found first on the include path (manual 35).
#pragma once

#include <Jolt/Geometry/RayCylinder.h>
#include <Jolt/Geometry/RaySphere.h>

JPH_NAMESPACE_BEGIN

static_assert(JPH_VERSION_MAJOR == 5 && JPH_VERSION_MINOR == 6 && JPH_VERSION_PATCH == 0, "derive engine/physics/jolt's replacement again against this Jolt's Jolt/Geometry/RayCapsule.h");

namespace JageCapsule {

JPH_INLINE double sClamp01(double inV)
{
	return inV < 0.0 ? 0.0 : (inV > 1.0 ? 1.0 : inV);
}

// Where a ray from outside first enters a sphere of radius inR at height inY on the axis, or -1 when it does not.
JPH_INLINE double sSphereEntry(const double inO[3], const double inD[3], double inY, double inR)
{
	const double oy = inO[1] - inY;
	const double a = inD[0] * inD[0] + inD[1] * inD[1] + inD[2] * inD[2];
	const double b = inO[0] * inD[0] + oy * inD[1] + inO[2] * inD[2];
	const double c = inO[0] * inO[0] + oy * oy + inO[2] * inO[2] - inR * inR;
	const double disc = b * b - a * c;
	if (disc < 0.0 || b >= 0.0)
		return -1.0;
	return c / (std::sqrt(disc) - b);
}

// Where a ray from outside first enters the side of the cylinder of radius inR between -inHalf and inHalf, or -1 when it does not.
JPH_INLINE double sSideEntry(const double inO[3], const double inD[3], double inHalf, double inR)
{
	const double a = inD[0] * inD[0] + inD[2] * inD[2];
	const double b = inO[0] * inD[0] + inO[2] * inD[2];
	const double c = inO[0] * inO[0] + inO[2] * inO[2] - inR * inR;
	const double disc = b * b - a * c;
	if (!(a > 0.0) || c <= 0.0 || disc < 0.0 || b >= 0.0)
		return -1.0;
	const double t = c / (std::sqrt(disc) - b);
	const double y = inO[1] + t * inD[1];
	return y >= -inHalf && y <= inHalf ? t : -1.0;
}

} // JageCapsule

/// Fraction along inRayDirection where the ray enters a capsule along Y, 0 when it starts inside, FLT_MAX when it misses.
/// Hit or miss is the ray's closest distance to the axis segment against the radius, in double, so a grazing ray decides as its neighbours do.
JPH_INLINE float RayCapsule(Vec3Arg inRayOrigin, Vec3Arg inRayDirection, float inCapsuleHalfHeight, float inCapsuleRadius)
{
	const double o[3] = { double(inRayOrigin.GetX()), double(inRayOrigin.GetY()), double(inRayOrigin.GetZ()) };
	const double d[3] = { double(inRayDirection.GetX()), double(inRayDirection.GetY()), double(inRayDirection.GetZ()) };
	const double hh = double(inCapsuleHalfHeight), r = double(inCapsuleRadius);
	const double dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];

	// Inside: the origin within the radius of the axis segment
	const double oy = o[1] < -hh ? o[1] + hh : (o[1] > hh ? o[1] - hh : 0.0);
	if (o[0] * o[0] + oy * oy + o[2] * o[2] <= r * r)
		return 0.0f;
	if (!(dd > 0.0))
		return FLT_MAX;

	// The ray as a segment that reaches past the capsule against the axis segment: closest points of two segments (Ericson 5.1.9)
	const double reach = (std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]) + hh + r) / std::sqrt(dd) + 1.0;
	const double d1[3] = { d[0] * reach, d[1] * reach, d[2] * reach };
	const double w[3] = { o[0], o[1] + hh, o[2] };
	const double a = dd * reach * reach, e = 4.0 * hh * hh, f = 2.0 * hh * w[1];
	const double c = d1[0] * w[0] + d1[1] * w[1] + d1[2] * w[2];
	double s = 0.0, t = 0.0;
	if (e <= 0.0)
		s = JageCapsule::sClamp01(-c / a);
	else
	{
		const double b = 2.0 * hh * d1[1];
		const double denom = a * e - b * b;
		s = denom > 0.0 ? JageCapsule::sClamp01((b * f - c * e) / denom) : 0.0;
		const double tn = b * s + f;
		if (tn < 0.0)
			s = JageCapsule::sClamp01(-c / a);
		else if (tn > e)
		{
			t = 1.0;
			s = JageCapsule::sClamp01((b - c) / a);
		}
		else
			t = tn / e;
	}
	const double gap[3] = { w[0] + d1[0] * s, w[1] + d1[1] * s - 2.0 * hh * t, w[2] + d1[2] * s };
	if (gap[0] * gap[0] + gap[1] * gap[1] + gap[2] * gap[2] > r * r)
		return FLT_MAX;

	// The first entry into the side or either cap; a ray that grazes it closer than rounding resolves meets it where it passes nearest
	double entry = -1.0;
	const double candidates[3] = { JageCapsule::sSideEntry(o, d, hh, r), JageCapsule::sSphereEntry(o, d, hh, r), JageCapsule::sSphereEntry(o, d, -hh, r) };
	for (const double candidate : candidates)
		if (candidate >= 0.0 && (entry < 0.0 || candidate < entry))
			entry = candidate;
	if (entry < 0.0)
		entry = s * reach;
	return entry < double(FLT_MAX) ? float(entry) : FLT_MAX;
}

JPH_NAMESPACE_END
