#ifndef GUARD_CONFIG_BOOK_H
#define GUARD_CONFIG_BOOK_H

// Offline opening book and hand plans (tools/ai-distill/book/make_book.py).
// Off by default: with this at 0, src/data/ai_book_data.inc is not linked and
// every lookup falls back to the ordinary AI search with zero ROM/save cost.
#ifndef AI_DISTILL_BOOK
#define AI_DISTILL_BOOK 0
#endif

#ifdef AI_BOOK_BUILD
// make AI_BOOK=1: enable the book table for test/size builds without editing
// config headers.
#undef AI_DISTILL_BOOK
#define AI_DISTILL_BOOK 1
#endif

#endif // GUARD_CONFIG_BOOK_H
