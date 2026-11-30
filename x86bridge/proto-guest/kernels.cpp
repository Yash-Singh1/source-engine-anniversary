// The matrix kernel includes ConcatTransforms from mathlib_base.cpp.
#include "kernels.h"

using Float4 = float __attribute__((vector_size(16)));
using fltx4 = Float4;

static Float4 LoadUnalignedSIMD(const float *address) {
    Float4 value;
    __builtin_memcpy(&value, address, sizeof(value));
    return value;
}

static void StoreUnalignedSIMD(float *address, Float4 value) {
    __builtin_memcpy(address, &value, sizeof(value));
}

static Float4 SplatXSIMD(Float4 v) { return __builtin_shufflevector(v, v, 0, 0, 0, 0); }
static Float4 SplatYSIMD(Float4 v) { return __builtin_shufflevector(v, v, 1, 1, 1, 1); }
static Float4 SplatZSIMD(Float4 v) { return __builtin_shufflevector(v, v, 2, 2, 2, 2); }
static Float4 MulSIMD(Float4 a, Float4 b) { return a * b; }
static Float4 AddSIMD(Float4 a, Float4 b) { return a + b; }
static Float4 AndSIMD(Float4 a, Float4 b) { return (Float4)((Bits4)a & (Bits4)b); }

#include "concat.inc"

extern "C" Word transform_batch(MatrixBatch *batch, const matrix3x4_t *inputs, Word rounds) {
    for (Word r = 0; r < rounds; ++r) {
        for (Word n = 0; n < 64; ++n)
            ConcatTransforms(batch->rows[n], inputs[(n + r) & 63], batch->rows[n], batch->mask);
    }
    Word result;
    __builtin_memcpy(&result, &batch->rows[0].m_flMatVal[0][3], sizeof(result));
    return result;
}

extern "C" Word walk_nodes(const Node *nodes, Word rounds, Word seed) {
    Word index = seed;
    Word total = 0;
    for (Word i = 0; i < rounds; ++i) {
        const Node &node = nodes[index];
        if (node.flags & total)
            total = (total << 5) + node.weight;
        else
            total ^= node.weight * 33;
        index = node.next;
    }
    return total;
}

extern "C" Word transform_points(float *output, const Vector3 *points, const float *row, Word rounds) {
    for (Word r = 0; r < rounds; ++r) {
        // Blend one component of a bone-space transform into each output.
#pragma clang loop vectorize(disable) interleave(disable) unroll(disable)
        for (Word n = 0; n < PointCount; ++n) {
            const auto &point = points[n];
            const float transformed = point.x * row[0] + point.y * row[1] + point.z * row[2] + row[3];
            output[n] = transformed + output[n] * row[4];
        }
    }
    Word result;
    __builtin_memcpy(&result, &output[0], sizeof(result));
    return result;
}

extern "C" Word copy_clear(Word *output, const Word *input, Word rounds) {
    Word result = 0;
    for (Word r = 0; r < rounds; ++r) {
        Word *copy = output;
        Word *clear = output + CopyWords;
        const auto byte = r & 255;
#if defined(__i386__)
        // Exercise the Windows-style string instructions without an imported CRT.
        const Word *src = input;
        Word count = CopyWords;
        asm volatile("rep movsl" : "+D"(copy), "+S"(src), "+c"(count) :: "memory");
        count = CopyWords;
        asm volatile("rep stosl" : "+D"(clear), "+c"(count) : "a"(byte * 0x01010101u) : "memory");
#else
        __builtin_memcpy_inline(copy, input, CopyWords * sizeof(Word));
        __builtin_memset(clear, byte, CopyWords * sizeof(Word));
        asm volatile("" ::: "memory");
#endif
        result += output[r % CopyWords] ^ output[CopyWords + r % CopyWords];
    }
    return result;
}
