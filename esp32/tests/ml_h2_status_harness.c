/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * The vendored MicroLink's RegisterResponse :status reader (a Muse patch in ml_coord.c) on the host:
 * tests/test_muse_ts.py lifts muse_hpack_int() and muse_h2_status() out of ml_coord.c as they are
 * (ML_H2_STATUS_SRC). Each argument is a header block in hex; each line printed is its :status (0: not
 * known). Each block gets a buffer of exactly its size.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include ML_H2_STATUS_SRC

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        size_t n = strlen(argv[i]) / 2;
        uint8_t *block = malloc(n ? n : 1);
        if (!block) {
            return 2;
        }
        for (size_t j = 0; j < n; j++) {
            unsigned v = 0;
            if (sscanf(argv[i] + 2 * j, "%2x", &v) != 1) {
                return 2;
            }
            block[j] = (uint8_t)v;
        }
        printf("%d\n", muse_h2_status(block, n));
        free(block);
    }
    return 0;
}
