/* The floating-point workload (VER-PERF-001): a gravitational simulation in
 * double precision, with square roots, divisions and fused multiply-adds, and
 * an escape-time fractal in single precision, which is multiplies, adds and
 * compares.
 *
 * Everything here is correctly rounded arithmetic under round-to-nearest, so
 * the checksum is the same on every machine (BEH-FP-001). Build with
 * -ffp-contract=off: the only fused operations are the ones written out.
 */
#include "benchmark.h"

enum { BODIES = 8, STEPS = 60000, GRID = 192, ITERATIONS = 96 };

struct body {
    double position[3];
    double velocity[3];
    double mass;
};

static struct body bodies[BODIES];

static uint64_t bits_of(double value) {
    union {
        double d;
        uint64_t u;
    } pun = {value};
    return pun.u;
}

static void advance(double dt) {
    for (int i = 0; i < BODIES; ++i) {
        for (int j = i + 1; j < BODIES; ++j) {
            double delta[3];
            double squared = 0.01;
            for (int axis = 0; axis < 3; ++axis) {
                delta[axis] = bodies[i].position[axis] - bodies[j].position[axis];
                squared = __builtin_fma(delta[axis], delta[axis], squared);
            }
            const double scale = dt / (squared * __builtin_sqrt(squared));
            for (int axis = 0; axis < 3; ++axis) {
                bodies[i].velocity[axis] -= delta[axis] * bodies[j].mass * scale;
                bodies[j].velocity[axis] += delta[axis] * bodies[i].mass * scale;
            }
        }
    }
    for (int i = 0; i < BODIES; ++i) {
        for (int axis = 0; axis < 3; ++axis) {
            bodies[i].position[axis] =
                __builtin_fma(dt, bodies[i].velocity[axis], bodies[i].position[axis]);
        }
    }
}

static uint64_t fractal(void) {
    uint64_t total = 0;
    for (int row = 0; row < GRID; ++row) {
        for (int column = 0; column < GRID; ++column) {
            const float cr = -2.0f + 2.5f * (float)column / (float)GRID;
            const float ci = -1.25f + 2.5f * (float)row / (float)GRID;
            float zr = 0.0f;
            float zi = 0.0f;
            int count = 0;
            while (count < ITERATIONS && zr * zr + zi * zi <= 4.0f) {
                const float next = zr * zr - zi * zi + cr;
                zi = 2.0f * zr * zi + ci;
                zr = next;
                ++count;
            }
            total = total * 3 + (uint64_t)count;
        }
    }
    return total;
}

uint64_t benchmark_run(void) {
    uint64_t state = 0x2545f4914f6cdd1du;
    for (int i = 0; i < BODIES; ++i) {
        for (int axis = 0; axis < 3; ++axis) {
            bodies[i].position[axis] = (double)(int64_t)(random_next(&state) >> 44) / 65536.0;
            bodies[i].velocity[axis] = (double)(int64_t)(random_next(&state) >> 48) / 1048576.0;
        }
        bodies[i].mass = 1.0 + (double)(random_next(&state) >> 60);
    }
    for (int step = 0; step < STEPS; ++step) {
        advance(0.0005);
    }
    uint64_t checksum = fractal();
    for (int i = 0; i < BODIES; ++i) {
        for (int axis = 0; axis < 3; ++axis) {
            checksum = checksum * 1099511628211u ^ bits_of(bodies[i].position[axis]);
            checksum = checksum * 1099511628211u ^ bits_of(bodies[i].velocity[axis]);
        }
    }
    return checksum;
}

const uint64_t benchmark_expected = 0x266f9b28fb201785u;
