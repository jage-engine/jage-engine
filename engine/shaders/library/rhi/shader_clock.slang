// source: own, manual 07 "Shader clock"
// The presentation clock as the CPU splits it in double (manual 07): a rate times the seconds without a float of the seconds.
module shader_clock;

// A clock: x, y, z the whole 256 s periods in bytes (least significant first), w the seconds within the period, [0, 256).
public static const float kClockPeriod = 256.0;

// Whole cycles (modulo 2^32) and the fraction in [0, 1) of a rate times the clock's seconds.
public struct ClockCycles {
    public uint whole;
    public float fraction;
};

// f times the byte n into whole and fraction: f's upper 16 bits times n are exact, its rest times n is below 2^-8
void add_scaled_byte(float f, float n, inout uint whole, inout float fraction) {
    float hi = floor(f * 65536.0) / 65536.0;
    float p = hi * n;
    float w = floor(p);
    whole += uint(w);
    fraction += (p - w) + (f - hi) * n;
}

ClockCycles positive_cycles(float4 clock, float rate) {
    ClockCycles c;
    float a = rate * kClockPeriod;
    float ia = floor(a);
    float f0 = a - ia;
    float g1 = f0 * 256.0;
    float i1 = floor(g1);
    float f1 = g1 - i1;
    float g2 = f1 * 256.0;
    float i2 = floor(g2);
    float f2 = g2 - i2;
    uint n0 = uint(clock.x), n1 = uint(clock.y), n2 = uint(clock.z);
    uint periods = n0 + (n1 << 8u) + (n2 << 16u);
    c.whole = uint(ia) * periods + uint(i1) * n1 + (uint(i1) * 256u + uint(i2)) * n2;
    c.fraction = 0.0;
    add_scaled_byte(f0, clock.x, c.whole, c.fraction);
    add_scaled_byte(f1, clock.y, c.whole, c.fraction);
    add_scaled_byte(f2, clock.z, c.whole, c.fraction);
    float p = rate * clock.w;
    float w = floor(p);
    c.whole += uint(w);
    c.fraction += p - w;
    float carry = floor(c.fraction);
    c.whole += uint(carry);
    c.fraction -= carry;
    return c;
}

// rate (cycles per second, either sign, |rate| below 2^24) times the clock's seconds
public ClockCycles clock_cycles(float4 clock, float rate) {
    ClockCycles c = positive_cycles(clock, abs(rate));
    if (rate >= 0.0) return c;
    ClockCycles n;
    n.whole = 0u - c.whole - (c.fraction > 0.0 ? 1u : 0u);
    n.fraction = c.fraction > 0.0 ? 1.0 - c.fraction : 0.0;
    if (n.fraction >= 1.0) { n.whole += 1u; n.fraction = 0.0; }
    return n;
}

// the fraction of rate times the clock's seconds: the phase of a loop of 1 / rate seconds
public float clock_phase(float4 clock, float rate) { return clock_cycles(clock, rate).fraction; }
