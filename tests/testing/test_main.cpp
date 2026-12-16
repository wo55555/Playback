#include "testing/fake_packet_codec.h"
#include "testing/test_framework.h"

int main(int argc, char** argv) {
    ::testing::InitTests(&argc, argv);
    playback::testing::FakePacketCodec codec;
    playback::ports::setPacketCodec(&codec);
    int const result = RUN_ALL_TESTS();
    playback::ports::setPacketCodec(nullptr);
    return result;
}
