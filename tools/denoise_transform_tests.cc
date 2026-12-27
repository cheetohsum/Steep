// SPDX-License-Identifier: GPL-3.0-or-later
#include "denoise_overlap_tests.h"

#include <iostream>

int main()
{
    try {
        checkDenoiseDct();
        checkDenoiseOverlap();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "Denoise transform and block overlap checks passed\n";
}
