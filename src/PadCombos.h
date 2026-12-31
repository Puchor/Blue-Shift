#ifndef PAD_COMBOS_H
#define PAD_COMBOS_H

#include <functional>

#include "InputEventPlus.h"

/**
 * @brief Menu functions for dance pads that only have arrows.
 *
 * Many pads have no Start or Back button. This turns stepping on two arrows at
 * once, or on one arrow twice, into those buttons. It only applies to dance
 * pads, and never while a song is being played.
 *
 * An arrow that is part of a combo is held back for a moment, until it is clear
 * whether the combo follows. That way, selecting something never moves the
 * selection first.
 */
namespace PadCombos {
using Sender = std::function<void(const InputEventPlus&)>;

/** @brief Returns true if the event was taken and must not be sent now. */
bool Handle(const InputEventPlus& input, const Sender& send);

/** @brief Call once per update: sends arrows that turned out to be alone. */
void Update(const Sender& send);

/** @brief Forget everything that was held back. */
void Reset();
}  // namespace PadCombos

#endif
