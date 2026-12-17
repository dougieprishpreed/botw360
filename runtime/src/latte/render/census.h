// The draw census (BOTW360_DRAW_CENSUS=1, test runs): what the game's draws ask of a renderer, gathered from the
// register file at each draw packet. Each distinct shader is translated to SPIR-V where it is bound
// (runtime/src/latte/shader), so the census shows what the translator takes from live play, with the formats of the
// render targets, textures and vertex attributes the draws use.
#pragma once
#include <stdint.h>

namespace latte::render {
bool census_on();
// at IT_DRAW_INDEX_2 / AUTO / IMMD, with the register file as it stands
void census_draw(const uint32_t* regs, uint32_t packet);
void census_event(const char* what);  // clears, copies: counted by name
void census_report();                 // a summary in the log
}  // namespace latte::render
