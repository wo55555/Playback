#pragma once

class ChunkPos;
class Dimension;

namespace playback::game::variants {

using ChunkCompletedCallback = void (*)(ChunkPos const& pos, Dimension const& dimension);

void setClientChunkCompletedCallback(ChunkCompletedCallback callback) noexcept;

[[nodiscard]] bool hookClientWorldChunk(bool enable);

} // namespace playback::game::variants
