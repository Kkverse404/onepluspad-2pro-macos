// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for the initial hall property published before ErhaiKeyboard registers.
#include "../KeyboardUart.h"
#include <assert.h>
#include <cstdio>
#include <string>
namespace {
struct Owner {
    std::string key;
    uint64_t value = 99;
    unsigned bits = 0;
    bool setProperty(const char *name, uint64_t next, unsigned width) {
        key = name ? name : "";
        value = next;
        bits = width;
        return true;
    }
};
}
int main()
{
    Owner owner;
    assert(erhaiuart::publishInitialHall(&owner, 0));
    assert(owner.key == "erhai-keyboard-hall" && owner.value == 0 && owner.bits == 32);
    assert(erhaiuart::publishInitialHall(&owner, 1));
    assert(owner.value == 1);
    owner.key.clear(); owner.value = 99; owner.bits = 0;
    assert(!erhaiuart::publishInitialHall(&owner, -1));
    assert(owner.key.empty() && owner.value == 99 && owner.bits == 0);
    assert(!erhaiuart::publishInitialHall(&owner, 2));
    std::puts("PASS keyboard hall publish host");
    return 0;
}
