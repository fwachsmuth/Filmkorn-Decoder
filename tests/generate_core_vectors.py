# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Independent binary64 oracle. Samples crossing the API are quantized to binary32."""
import itertools
import math
import struct
import sys
from decimal import Decimal, localcontext
from pathlib import Path


def f32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


def adjacent_f32(value, step):
    bits, = struct.unpack("<I", struct.pack("<f", value))
    return struct.unpack("<f", struct.pack("<I", bits + step))[0]


def toe_relative_exposure(base, signal, gamma):
    return ((base / signal).ln() / gamma).exp() - 1


def toe_sweep(base, gamma):
    """Direct high-precision power-law oracle with both ADC-input neighbors."""
    with localcontext() as context:
        context.prec = 80
        ideal_base = Decimal(base)
        quantized_base = Decimal(f32(base))
        gamma = Decimal(f32(gamma))
        scale = Decimal("0.25")
        # Eight logarithmic intervals per decade on each side of the base.
        magnitudes = [Decimal(10) ** (Decimal(i) / 8) for i in range(-112, -15)]
        points = [(sign * magnitude, None) for sign in (-1, 1) for magnitude in magnitudes]
        points.append((Decimal(0), None))

        for step in (-1, 1):
            neighbor = Decimal(adjacent_f32(float(quantized_base), step))
            boundary = (neighbor + quantized_base) / 2
            transition = toe_relative_exposure(ideal_base, boundary, gamma)
            # Avoid a midpoint tie and test both sides of the actual rounding boundary.
            points.extend((transition * Decimal(factor), None) for factor in ("0.99", "1.01"))
            points.append((toe_relative_exposure(ideal_base, neighbor, gamma), neighbor))

        rows = []
        for exposure, neighbor in sorted(points):
            ideal_signal = (neighbor if neighbor is not None
                            else ideal_base * (-gamma * (1 + exposure).ln()).exp())
            signal = f32(float(ideal_signal))
            expected = scale * toe_relative_exposure(quantized_base, Decimal(signal), gamma)
            rows.append((float(exposure), signal, f32(float(expected))))
        return rows


def triple(values):
    return "{" + ", ".join(format(value, ".17g") for value in values) + "}"


def negative_vectors():
    orange = (0.79, 0.33, 0.117)
    gamma = (0.72, 0.61, 0.49)
    scale = (0.25, 0.25, 0.25)
    cases = []
    for model in ("StraightLine", "CalibratedToe"):
        for exposure in [(0.125,) * 3, (0.5,) * 3, (1,) * 3, (2,) * 3, (16,) * 3,
                         (0.23, 1.7, 4.5), (1e-7, 3e-7, 8e-7)]:
            if model == "StraightLine" and exposure[0] < 1e-6:
                continue
            response = exposure if model == "StraightLine" else tuple(1 + e for e in exposure)
            signal = [b * e ** -f32(g) for b, e, g in zip(orange, response, gamma)]
            cases.append((model, orange, signal, gamma, scale,
                          tuple(k * e for k, e in zip(scale, exposure))))

    cases.append(("StraightLine", (0.5,) * 3, (0.0625, 0.125, 0.25), (0.6,) * 3,
                  (1,) * 3, tuple((0.5 / t) ** (1 / f32(0.6)) for t in (0.0625, 0.125, 0.25))))
    tiny = f32(1e-40)
    cases.append(("StraightLine", (1,) * 3, (1e-30,) * 3, (0.6,) * 3, (tiny,) * 3,
                  (tiny * (1 / f32(1e-30)) ** (1 / f32(0.6)),) * 3))
    return cases


def flat_vectors():
    """Horizontal shading lets the 2-D separable filters reduce to a 1-D oracle."""
    width, analysis, grid = 513, 512, 256
    confirmed = (13, 506)
    left = math.ceil(confirmed[0] * analysis / width)
    right = math.floor(confirmed[1] * analysis / width)
    source = []
    for x in range(width):
        if not confirmed[0] <= x < confirmed[1]:
            source.append((f32(-0.2), f32(1.7), f32(1.1)))  # holder/leak
        else:
            u = (x + .5) / width
            source.append(tuple(f32(value) for value in
                                (.62 - .26 * u, .45 + .22 * u, .31 - .18 * u * u)))
    source[293] = (f32(.012), f32(.017), f32(.008))  # isolated defect column

    def overlap_resample(values, count):
        ratio = len(values) / count
        return [math.fsum(values[j] * max(0, min((i + 1) * ratio, j + 1) - max(i * ratio, j))
                          for j in range(len(values))) / ratio for i in range(count)]

    def bounded(values, i):
        return values[min(max(i, 0), len(values) - 1)]

    weights = [math.exp(-0.5 * (i / 2) ** 2) for i in range(-6, 7)]
    gains = []
    for values in zip(*source):
        a = overlap_resample(values, analysis)
        a = [a[min(max(i, left), right - 1)] for i in range(analysis)]
        median = [sorted(bounded(a, i + off) for off in range(-3, 4))[3] for i in range(analysis)]
        blur = [math.fsum(weight * bounded(median, i + off)
                          for off, weight in zip(range(-6, 7), weights)) / math.fsum(weights)
                for i in range(analysis)]
        q = overlap_resample(blur, grid)
        mu = [value for i, value in enumerate(q) if left <= (i + .5) * analysis / grid < right]
        gains.append([math.fsum(mu) / len(mu) / value for value in q])

    def sample(values, x):
        i = min(max((x + .5) / width * grid - .5, 0), grid - 1)
        lo, fraction = int(i), i % 1
        return bounded(values, lo) * (1 - fraction) + bounded(values, lo + 1) * fraction

    brightness = [3 / math.fsum(1 / gain for gain in rgb) for rgb in zip(*gains)]
    target = float(-.125), .75, 2.0
    positions = [0, 9, 13, 14, 43, 102, 171, 256, 291, 293, 295, 350, 488, 503, 504, 512]
    probes = [(x, [value * sample(channel, x) for value, channel in zip(target, gains)],
               [value * sample(brightness, x) for value in target]) for x in positions]
    return source, probes, [left / analysis, right / analysis]


def asymmetric_flat():
    """Direct 2-D convolution on a small raster with known origin and orientation."""
    w, h = 11, 9
    fields = [[[f32(value) for value in (0.32 + .015 * x + .012 * y,
                                        .55 - .002 * x * y - .009 * y,
                                        .18 + .0013 * x * x + .006 * y)]
               for x in range(w)] for y in range(h)]
    fields[4][7] = [f32(.014), f32(.008), f32(.006)]

    def bounded(image, x, y):
        return image[min(max(y, 0), h - 1)][min(max(x, 0), w - 1)]

    median = [[[sorted(bounded(fields, x + dx, y + dy)[c]
                       for dx in range(-3, 4) for dy in range(-3, 4))[24]
                for c in range(3)] for x in range(w)] for y in range(h)]
    weights = [(dx, dy, math.exp(-(dx * dx + dy * dy) / 8))
               for dx in range(-6, 7) for dy in range(-6, 7)]
    denominator = math.fsum(weight for _, _, weight in weights)
    prepared = [[[math.fsum(weight * bounded(median, x + dx, y + dy)[c]
                            for dx, dy, weight in weights) / denominator
                  for c in range(3)] for x in range(w)] for y in range(h)]
    mean = [math.fsum(pixel[c] for row in prepared for pixel in row) / (w * h) for c in range(3)]
    gains = [[mu / value for mu, value in zip(mean, pixel)] for row in prepared for pixel in row]
    return [pixel for row in fields for pixel in row], gains


def main(path):
    lines = ["// Generated by generate_core_vectors.py", "constexpr NegativeVector negativeVectors[] = {"]
    for model, base, signal, gamma, scale, result in negative_vectors():
        subtract = int(model == "CalibratedToe")
        input_reference = [f32(k) * ((f32(b) / f32(i)) ** (1 / f32(g)) - subtract)
                           for b, i, g, k in zip(base, signal, gamma, scale)]
        vectors = ", ".join(triple(values) for values in
                            (base, signal, gamma, scale, result, input_reference))
        lines.append("    {FilmCurve::" + model + ", " + vectors + "},")
    source, probes, edges = flat_vectors()
    lines.extend(["};", "constexpr Triple flatReference[] = {"])
    lines.extend("    " + triple(row) + "," for row in source)
    lines.extend(["};", "constexpr FlatVector flatVectors[] = {"])
    lines.extend(f"    {{{x}, {triple(rgb)}, {triple(brightness)}}}," for x, rgb, brightness in probes)
    lines.extend(["};", "constexpr double flatEdges[] = {" + ", ".join(map(str, edges)) + "};"])
    asymmetric, gains = asymmetric_flat()
    for label, rows in (("asymmetricReference", asymmetric), ("asymmetricGains", gains)):
        lines.append(f"constexpr Triple {label}[] = {{")
        lines.extend("    " + triple(row) + "," for row in rows)
        lines.append("};")
    lines.append("const ToeSweep toeSweeps[] = {")
    for base, gamma in ((0.79, 0.72), (0.33, 0.61), (0.117, 0.49), (0.125, 0.72)):
        lines.append(f"    {{{base}, {gamma}, {{")
        lines.extend("        " + triple(row) + "," for row in toe_sweep(base, gamma))
        lines.append("    }},")
    lines.append("};")
    # Independent finite-input oracles. Decimal arithmetic starts after the
    # same binary32 input quantization as the public API.
    lines.append("constexpr MonoFixture monoFixtures[] = {")
    with localcontext() as ctx:
        ctx.prec = 180
        for gamma in (.05, .1, .6, 1, 2, 5, 1e-16):
            g = Decimal(f32(gamma))
            cases = [([2**-8, 2**-8, 2**16], [1, 1, 1]),
                     ([.25, 4, .25], [1, 3, 2])]
            if gamma >= .05:
                cases.extend([([2**-8, 2**-8, adjacent_f32(2**16, step)], [1, 1, 1])
                              for step in (-1, 1)])
                cases.append(([.25, adjacent_f32(4, 1), .25], [1, 3, 2]))
            for samples, weights in cases:
                # Small integer powers give a single exact rational product,
                # independent of the production weighted-log implementation.
                product = math.prod(Decimal(v)**w for v, w in zip(samples, weights))
                ratio = (-product.ln() / (sum(weights)*g)).exp()
                for perm in set(itertools.permutations(zip(samples, weights))):
                    signal, weight = zip(*perm)
                    lines.append("    {" + ", ".join([triple(signal), triple(weight),
                        str(float(g)), str(f32(float(ratio))), str(f32(float(ratio-1)))]) + "},")
    lines.append("};")
    lines.append("constexpr MatrixFixture matrixFixtures[] = {")
    with localcontext() as ctx:
        ctx.prec = 300
        for black in [(0,0,0), (0,.5,0), (1,0,0), (2**-100,1,0)]:
            for perm in itertools.permutations(range(3)):
                signal = [(2**60,1,2**60)[i] for i in perm]
                offset = [black[i] for i in perm]
                row = [(1,1,-1)[i] for i in perm]
                result = sum(Decimal(c)*(Decimal(v)-Decimal(b)) for c,v,b in zip(row,signal,offset))
                lines.append("    {" + ", ".join([triple(signal),triple(offset),triple(row),
                                                   str(f32(float(result)))]) + "},")
    lines.append("};")
    Path(path).write_text("\n".join(lines) + "\n")


if __name__ == "__main__":
    main(sys.argv[1])
