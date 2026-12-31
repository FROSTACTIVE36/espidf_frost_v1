#pragma once

#include <cstdint>

#include "LovyanGFX.hpp"
#include "aura_types.hpp"

/*
 * Renderer for the FROST Aura eyes and reminder cards on the 240x240 round
 * display. Draws into any LovyanGFX target (the PSRAM screen sprite).
 */

const char* aura_expr_label(AuraExpr expr);
const char* aura_expr_kind(AuraExpr expr);       // "MOOD" or "REACTION"
uint32_t aura_expr_duration_ms(AuraExpr expr);   // one animation cycle
bool aura_expr_loops(AuraExpr expr);

const char* aura_card_name(AuraCard card);

/* Draw one frame of an expression, t_ms after it started. */
void aura_draw_face(lgfx::LovyanGFX& gfx, AuraExpr expr, uint32_t t_ms, bool show_label);

/*
 * Draw one frame of a live expression (sent from the FROST console, see
 * aura_live.hpp). Returns false if index is not loaded.
 */
bool aura_draw_live(lgfx::LovyanGFX& gfx, int index, uint32_t t_ms, bool show_label);

/* Draw a static reminder card. time_text may be nullptr. */
/* message replaces the card's line (e.g. the medicine or custom label) when not null. */
void aura_draw_card(lgfx::LovyanGFX& gfx, AuraCard card, const AuraCardStats& stats, const char* time_text,
                    const char* message = nullptr, const AuraTitleStyle& title = {});
