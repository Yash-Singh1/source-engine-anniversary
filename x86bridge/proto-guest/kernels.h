#pragma once
using Word = unsigned int;
using Bits4 = Word __attribute__((vector_size(16)));
struct matrix3x4_t { float m_flMatVal[3][4]; };
struct MatrixBatch { Bits4 mask; matrix3x4_t rows[64]; };
struct Node { Word next; Word flags; Word weight; };

extern "C" Word transform_batch(MatrixBatch *, const matrix3x4_t *, Word);
extern "C" Word walk_nodes(const Node *, Word, Word);

struct Vector3 { float x, y, z; };
constexpr Word PointCount = 256;
constexpr Word CopyWords = 128;

extern "C" Word transform_points(float *, const Vector3 *, const float *, Word);
extern "C" Word copy_clear(Word *, const Word *, Word);
