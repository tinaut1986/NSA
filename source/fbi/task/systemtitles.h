#pragma once

// What one of the console's own titles is, by its ID: "Infrared (ir)". False (and an empty text) for any other title,
// and for the ones not known.
bool task_system_title_name(u64 titleId, char* out, size_t size);
