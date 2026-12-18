#include "testing/test_framework.h"

int main(int argc, char** argv) {
    ::testing::InitTests(&argc, argv);
    return RUN_ALL_TESTS();
}
