#include "x86bridge.h"
#include "kernels.h"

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
#include <sys/mman.h>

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
    if (argc != 4 || x86b_init() != 0)
        return 2;
    std::ifstream input(argv[1], std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(input)), {});
    const x86b_gptr code = x86b_map(0, bytes.size(), PROT_READ | PROT_WRITE);
    if (!code || bytes.empty())
        return 2;
    std::memcpy(x86b_host(code), bytes.data(), bytes.size());
    if (x86b_protect(code, bytes.size(), PROT_READ | PROT_EXEC) != 0)
        return 2;

    const Word matrix_symbol = std::strtoul(argv[2], nullptr, 16);
    const Word walk_symbol = std::strtoul(argv[3], nullptr, 16);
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

    const x86b_gptr guest_batch = x86b_map(0, sizeof(initial), PROT_READ | PROT_WRITE);
    const x86b_gptr guest_inputs = x86b_map(0, sizeof(inputs), PROT_READ | PROT_WRITE);
    if (!guest_batch || !guest_inputs)
        return 2;
    std::memcpy(x86b_host(guest_inputs), inputs, sizeof(inputs));
    auto native_matrix = [&] {
        auto batch = initial;
        return transform_batch(&batch, inputs, matrix_rounds);
    };
    auto guest_matrix = [&] {
        std::memcpy(x86b_host(guest_batch), &initial, sizeof(initial));
        const Word args[] = {guest_batch, guest_inputs, matrix_rounds};
        const x86b_call_desc descriptor{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 3};
        return x86b_call(code + matrix_symbol, &descriptor).u32;
    };

    const Word checksum = native_matrix();
    if (guest_matrix() != checksum)
        return std::fprintf(stderr, "Matrix warm-up mismatch\n"), 1;
    const double native_ms = median(native_matrix, checksum);
    const double guest_ms = median(guest_matrix, checksum);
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
        const x86b_gptr guest_nodes = x86b_map(0, size, PROT_READ | PROT_WRITE);
        if (!guest_nodes)
            return 2;
        std::memcpy(x86b_host(guest_nodes), nodes.data(), size);
        auto native_walk = [&] { return walk_nodes(nodes.data(), walk_rounds, 0); };
        auto guest_walk = [&] {
            const Word args[] = {guest_nodes, walk_rounds, 0};
            const x86b_call_desc descriptor{X86B_CDECL, X86B_RET_U32, 0, 0, 0, args, 3};
            return x86b_call(code + walk_symbol, &descriptor).u32;
        };
        const Word expected = native_walk();
        if (guest_walk() != expected)
            return std::fprintf(stderr, "Walk warm-up mismatch\n"), 1;
        const double host = median(native_walk, expected);
        const double guest = median(guest_walk, expected);
        std::printf("walk %u KiB, %u nodes visited, arm64 %.3f ms, i386/FEX %.3f ms, %.2fx, %08x\n",
                    static_cast<unsigned>(size / 1024), walk_rounds, host, guest, guest / host, expected);
    }
    x86b_shutdown();
}
