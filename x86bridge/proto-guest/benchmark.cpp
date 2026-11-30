#include "x86bridge.h"
#include "kernels.h"
#include "kernel_offsets.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>
#include <string_view>

template<class Fn>
static double median(Fn run, Word expected) {
    using Clock = std::chrono::steady_clock;
    std::array<double, 9> elapsed;
    for (double &sample : elapsed) {
        const auto start = Clock::now();
        const Word result = run();
        sample = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (result != expected) {
            std::fprintf(stderr, "Checksum mismatch: %08x != %08x\n", result, expected);
            std::exit(1);
        }
    }
    std::sort(elapsed.begin(), elapsed.end());
    return elapsed[elapsed.size() / 2];
}

int main(int argc, char **argv) {
    const bool shared = argc == 3 && std::string_view(argv[2]) == "--shared-code-page";
    if ((argc != 2 && !shared) || x86b_init() != 0)
        return 2;
    std::ifstream input(argv[1], std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(input)), {});
    // By default the entire 16 KiB host page belongs to code. The shared
    // variant puts the first writable data allocation on the same host page.
    constexpr size_t host_page_size = 16384;
    constexpr size_t guest_page_size = 4096;
    if (bytes.empty() || (shared && bytes.size() > host_page_size - guest_page_size))
        return 2;
    const size_t code_size = shared ? bytes.size() :
        ((bytes.size() + host_page_size - 1) / host_page_size) * host_page_size;
    const x86b_gptr code = x86b_map(0, code_size, X86B_PROT_R | X86B_PROT_W);
    if (!code)
        return 2;
    std::memcpy(x86b_host(code), bytes.data(), bytes.size());
    if (x86b_protect(code, code_size, X86B_PROT_R | X86B_PROT_X) != 0)
        return 2;

    constexpr Word matrix_rounds = 150000;
    constexpr Word walk_rounds = 8000000;
    matrix3x4_t inputs[64]{};
    MatrixBatch initial{{0, 0, 0, ~Word{0}}, {}};
    std::mt19937 random(2861);
    for (unsigned n = 0; n < 64; ++n) {
        for (unsigned row = 0; row < 3; ++row) {
            inputs[n].m_flMatVal[row][row] = 1.0f;
            if (row < 2)
                inputs[n].m_flMatVal[row][row + 1] = static_cast<float>(random() % 32) / 32768.0f;
            inputs[n].m_flMatVal[row][3] = static_cast<float>(random() % 32) / 1024.0f;
            initial.rows[n].m_flMatVal[row][row] = 1.0f;
        }
    }

    const x86b_gptr guest_batch = x86b_map(0, sizeof(initial), X86B_PROT_R | X86B_PROT_W);
    const x86b_gptr guest_inputs = x86b_map(0, sizeof(inputs), X86B_PROT_R | X86B_PROT_W);
    if (!guest_batch || !guest_inputs)
        return 2;
    std::memcpy(x86b_host(guest_inputs), inputs, sizeof(inputs));
    MatrixBatch native_batch;
    auto native_matrix = [&] {
        native_batch = initial;
        return transform_batch(&native_batch, inputs, matrix_rounds);
    };
    auto guest_matrix = [&] {
        std::memcpy(x86b_host(guest_batch), &initial, sizeof(initial));
        const Word args[] = {guest_batch, guest_inputs, matrix_rounds};
        const x86b_call_desc descriptor{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 3};
        return x86b_call(code + transform_batch_offset, &descriptor).u32;
    };

    const Word checksum = native_matrix();
    if (guest_matrix() != checksum)
        return std::fprintf(stderr, "Matrix warm-up mismatch\n"), 1;
    const double native_ms = median(native_matrix, checksum);
    const double guest_ms = median(guest_matrix, checksum);
    if (std::memcmp(x86b_host(guest_batch), &native_batch, sizeof(native_batch)) != 0)
        return std::fprintf(stderr, "Matrix output mismatch\n"), 1;
    std::printf("concat %u transforms, arm64 %.3f ms, i386/FEX %.3f ms, %.2fx, %08x\n",
                64 * matrix_rounds, native_ms, guest_ms, guest_ms / native_ms, checksum);

    for (const Word count : {1024u, 65536u}) {
        std::vector<Node> nodes(count);
        std::vector<Word> order(count);
        for (Word n = 0; n < count; ++n)
            order[n] = n;
        std::shuffle(order.begin(), order.end(), random);
        for (Word n = 0; n < count; ++n)
            nodes[order[n]] = {order[(n + 1) % count], static_cast<Word>(random() & 255),
                               static_cast<Word>(random())};
        const auto size = nodes.size() * sizeof(Node);
        const x86b_gptr guest_nodes = x86b_map(0, size, X86B_PROT_R | X86B_PROT_W);
        if (!guest_nodes)
            return 2;
        std::memcpy(x86b_host(guest_nodes), nodes.data(), size);
        auto native_walk = [&] { return walk_nodes(nodes.data(), walk_rounds, 0); };
        auto guest_walk = [&] {
            const Word args[] = {guest_nodes, walk_rounds, 0};
            const x86b_call_desc descriptor{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 3};
            return x86b_call(code + walk_nodes_offset, &descriptor).u32;
        };
        const Word expected = native_walk();
        if (guest_walk() != expected)
            return std::fprintf(stderr, "Walk warm-up mismatch\n"), 1;
        const double host = median(native_walk, expected);
        const double guest = median(guest_walk, expected);
        std::printf("walk %u KiB, %u nodes visited, arm64 %.3f ms, i386/FEX %.3f ms, %.2fx, %08x\n",
                    static_cast<unsigned>(size / 1024), walk_rounds, host, guest, guest / host, expected);
    }
    constexpr Word point_rounds = 32768;
    const float row[] = {0.125f, -0.25f, 0.5f, 0.0625f, 0.5f};
    std::array<Vector3, PointCount> points;
    for (auto &point : points) {
        point = {static_cast<float>(random() % 4096), static_cast<float>(random() % 4096),
                 static_cast<float>(random() % 4096)};
    }
    std::array<float, PointCount> output;
    const x86b_gptr guest_points = x86b_map(0, sizeof(points), X86B_PROT_R | X86B_PROT_W);
    const x86b_gptr guest_row = x86b_map(0, sizeof(row), X86B_PROT_R | X86B_PROT_W);
    const x86b_gptr guest_output = x86b_map(0, sizeof(output), X86B_PROT_R | X86B_PROT_W);
    if (!guest_points || !guest_row || !guest_output)
        return 2;
    std::memcpy(x86b_host(guest_points), points.data(), sizeof(points));
    std::memcpy(x86b_host(guest_row), row, sizeof(row));
    auto native_points = [&] {
        output.fill(0);
        return transform_points(output.data(), points.data(), row, point_rounds);
    };
    auto guest_transform = [&] {
        std::memset(x86b_host(guest_output), 0, sizeof(output));
        const Word args[] = {guest_output, guest_points, guest_row, point_rounds};
        const x86b_call_desc descriptor{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 4};
        return x86b_call(code + transform_points_offset, &descriptor).u32;
    };

    const Word point_checksum = native_points();
    if (guest_transform() != point_checksum)
        return std::fprintf(stderr, "Scalar transform warm-up mismatch\n"), 1;
    const double native_points_ms = median(native_points, point_checksum);
    const double guest_points_ms = median(guest_transform, point_checksum);
    if (std::memcmp(x86b_host(guest_output), output.data(), sizeof(output)) != 0)
        return std::fprintf(stderr, "Scalar transform output mismatch\n"), 1;
    std::printf("scalar %u points, arm64 %.3f ms, i386/FEX %.3f ms, %.2fx, %08x\n",
                PointCount * point_rounds, native_points_ms, guest_points_ms, guest_points_ms / native_points_ms,
                point_checksum);

    constexpr Word copy_rounds = 262144;
    std::array<Word, CopyWords> copy_input;
    std::array<Word, CopyWords * 2> copy_output;
    for (auto &word : copy_input)
        word = static_cast<Word>(random());
    const x86b_gptr guest_copy_in = x86b_map(0, sizeof(copy_input), X86B_PROT_R | X86B_PROT_W);
    const x86b_gptr guest_copy_out = x86b_map(0, sizeof(copy_output), X86B_PROT_R | X86B_PROT_W);
    if (!guest_copy_in || !guest_copy_out)
        return 2;
    std::memcpy(x86b_host(guest_copy_in), copy_input.data(), sizeof(copy_input));
    auto native_copy = [&] { return copy_clear(copy_output.data(), copy_input.data(), copy_rounds); };
    auto guest_copy = [&] {
        const Word args[] = {guest_copy_out, guest_copy_in, copy_rounds};
        const x86b_call_desc descriptor{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 3};
        return x86b_call(code + copy_clear_offset, &descriptor).u32;
    };

    const Word copy_checksum = native_copy();
    if (guest_copy() != copy_checksum)
        return std::fprintf(stderr, "Copy and clear warm-up mismatch\n"), 1;
    const double native_copy_ms = median(native_copy, copy_checksum);
    const double guest_copy_ms = median(guest_copy, copy_checksum);
    if (std::memcmp(x86b_host(guest_copy_out), copy_output.data(), sizeof(copy_output)) != 0)
        return std::fprintf(stderr, "Copy and clear output mismatch\n"), 1;
    std::printf("copy and clear %u MiB, arm64 %.3f ms, i386/FEX %.3f ms, %.2fx, %08x\n",
                copy_rounds * static_cast<Word>(sizeof(copy_output)) / (1024 * 1024),
                native_copy_ms, guest_copy_ms, guest_copy_ms / native_copy_ms, copy_checksum);

    x86b_shutdown();
}
