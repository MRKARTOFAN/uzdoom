#pragma once

// [Karto] Find answers from an index that is only valid while its buffer is unwritten; code that changes script array
// elements outside the array natives must note it here.

// [Karto] The buffer (TArray::Data()) may have changed.
void ArrayIndexNoteData(const void *data);
// [Karto] The element at this address may have changed (the address may be anywhere, not only in an array).
void ArrayIndexNoteElement(const void *address);
// [Karto] The buffer is being freed.
void ArrayIndexDropData(const void *data);
// [Karto] Script arrays were rebuilt from outside the natives (a game was loaded).
void ArrayIndexClearAll();
// [Karto] A world tic starts.
void ArrayIndexTic();
