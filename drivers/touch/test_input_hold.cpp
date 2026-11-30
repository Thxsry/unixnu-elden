// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "EldenInputTest.h"
#include <cassert>
#include <cstdio>
int main(){
    EldenInputRequest r{};
    assert(eldenInputParse("hold 12000 20000 700",r));
    assert(r.kind==EldenInputKind::Hold && r.x1==12000 && r.y1==20000 && r.durationMs==700);
    assert(!eldenInputParse("hold 0 0 249",r));
    assert(!eldenInputParse("hold 0 0 1501",r));
    assert(!eldenInputParse("hold 0 0 700 extra",r));
    assert(eldenInputParse("swipe 1 2 3 4 120",r) && r.paced120);
    assert(eldenInputParse("tap 1 2",r) && r.kind==EldenInputKind::Tap);
    std::puts("PASS: bounded gallery long-press HID parser and existing gestures");
}
