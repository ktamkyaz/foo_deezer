#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace foodeez {
// Walk the full playlist, starting at the focused row and wrapping once.
template<typename Visit>
void visit_playlist_rows(size_t count, size_t focus, Visit visit) {
    if (focus >= count) focus = 0;
    for (size_t i = focus; i < count; ++i) visit(i);
    for (size_t i = 0; i < focus; ++i) visit(i);
}

template<typename Fetch>
void fetch_audio_batches(const std::vector<int64_t>& pending, Fetch fetch) {
    constexpr size_t batch_size = 25;
    for (size_t first = 0; first < pending.size(); first += batch_size) {
        const auto end = std::min(pending.size(), first + batch_size);
        fetch(std::vector<int64_t>(pending.begin() + first, pending.begin() + end));
    }
}
}
