#pragma once

// What one of the console's own titles is, by its ID: "Infrared (ir)". False (and an empty text) for any other title,
// and for the ones not known.
bool task_system_title_name(u64 titleId, char* out, size_t size);
// The banner of some has no real name ("???" in System Transfer's, a space in the HOME Menu's camera): `name`, as read from
// it, becomes the table's. True when it did.
bool task_system_title_rename(u64 titleId, char* name, size_t size);
