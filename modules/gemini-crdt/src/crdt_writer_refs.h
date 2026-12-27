#pragma once

#include "crdt_object.h"

namespace gemini_crdt {

// Visit borrowed dots in index order. The callback must not mutate the store.
template <class Visit>
void ForEachStoreDot(const CrdtState& state, Visit visit) {
  if (const auto* set = state.Set()) {
    for (const auto& [dot, member] : set->by_dot) visit(dot);
  } else if (const auto* reg = state.Reg()) {
    for (const auto& entry : reg->entries) visit(entry.dot);
  } else if (const auto* map = state.Map()) {
    for (const auto& [dot, field] : map->by_dot) visit(dot);
  }
}

// A writer may appear more than once. A reset can refer to a different
// writer from the slot it observed, including after the slot is folded.
template <class Mark>
void ForEachPayloadWriter(const CrdtState& state, Mark mark) {
  ForEachStoreDot(state, [&](const Dot& dot) { mark(dot.writer); });
  auto counter = [&](const CounterState& c) {
    if (c.folded.active && c.folded.reset_gen > 0) mark(c.folded.rdot.writer);
    for (const auto& [writer, slot] : c.slots) mark(writer);
    for (const auto& [writer, base] : c.bases) {
      mark(writer);
      mark(base.rdot.writer);
    }
  };
  if (const auto* c = state.Counter()) counter(*c);
  if (const auto* map = state.Map()) {
    for (const auto& [field, value] : map->fields) counter(value.counter);
  }
}

// Keep this separate from the payload. The convergence digest omits tombstones.
template <class Mark>
void ForEachTombstoneWriter(const TombstoneMap& tombstones, Mark mark) {
  for (const auto& [remover, removed] : tombstones) {
    mark(remover.writer);
    for (const Dot& dot : removed) mark(dot.writer);
  }
}

}  // namespace gemini_crdt
