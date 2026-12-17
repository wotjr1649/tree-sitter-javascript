#include "tree_sitter/parser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum TokenType {
    AUTOMATIC_SEMICOLON,
    TEMPLATE_CHARS,
    TERNARY_QMARK,
    HTML_COMMENT,
    LOGICAL_OR,
    ESCAPE_SEQUENCE,
    REGEX_PATTERN,
    JSX_TEXT,
    // Never returned: only their validity is read (see grammar.js).
    BINDING_END,
    KEYWORD_CONTINUES,
    RESTRICTED_KEYWORD, // Never returned: only its validity is read (see grammar.js).
    DECLARATION_END,
    GENERATOR_METHOD_CONTINUES,
    STATIC_BEFORE_GET_FIELD,
    AWAIT_OPERAND_CONTINUES,
    CONTEXT_IDENTIFIER,
    ENTER_PLAIN,
    ENTER_AWAIT,
    ENTER_YIELD,
    ENTER_BOTH,
    ENTER_PLAIN_EXPRESSION,
    ENTER_ASYNC_ARROW,
    ENTER_STATIC_BLOCK,
    LEAVE_CONTEXT,
    LEAVE_CONCISE_BODY,
    YIELD_OPERAND,
    YIELD_LINE_TERMINATOR,
    ANNEX_PREFIX,
    AWAIT_USING,
    JSX_ATTRIBUTE_CHARACTER_REFERENCE,
    JSX_DOUBLE_STRING_FRAGMENT,
    JSX_SINGLE_STRING_FRAGMENT,
    ARROW_FUNCTION_END,
    POSTFIX_UPDATE_END,
    AWAIT_USING_ASI,
    CONTEXT_AWAIT,
    LEAVE_ARROW_BODY,
    ENTER_ARROW_BLOCK,
    ENTER_ASYNC_ARROW_BLOCK,
    ARROW_BODY_OPERAND,
};

enum Context {
    AWAIT_CONTEXT = 1,
    YIELD_CONTEXT = 2,
    ASYNC_ARROW_CONTEXT = 4,
};

// Keep the two-bit await/yield stack ahead of the async-arrow bitmap.
// shortcut: excess scopes use the base lexer until they close; use parser states if deeper nesting needs full context.
enum {
    SCOPE_HEADER_SIZE = 6,
    // Scope depths fit below the serialized flags.
    ANNEX_PENDING = 0x8000,
    ASI_PENDING = 0x4000,
    ANNEX_PREFIX_PENDING = 0x2000,
    DECLARATION_PENDING = 0x1000,
    // No other path sets both bits: recovery from _arrow_body_operand may end its statement at a line break.
    ARROW_RECOVERY = ANNEX_PREFIX_PENDING | DECLARATION_PENDING,
    SCOPE_BYTES = TREE_SITTER_SERIALIZATION_BUFFER_SIZE - SCOPE_HEADER_SIZE,
};

typedef struct {
    uint32_t overflow;
    uint16_t depth;
    uint16_t pending_token;
    bool annex_pending;
    uint8_t flags[SCOPE_BYTES];
    uint8_t async_arrows[(SCOPE_BYTES + 1) / 2];
} Scanner;

void *tree_sitter_javascript_external_scanner_create(void) { return calloc(1, sizeof(Scanner)); }

void tree_sitter_javascript_external_scanner_destroy(void *payload) { free(payload); }

unsigned tree_sitter_javascript_external_scanner_serialize(void *payload, char *buffer) {
    const Scanner *scanner = payload;
    if (!scanner->depth && !scanner->annex_pending && !scanner->pending_token) return 0;

    unsigned length = (scanner->depth + 3) / 4;
    memcpy(buffer, &scanner->overflow, sizeof(scanner->overflow));
    uint16_t state = scanner->depth | (scanner->annex_pending ? ANNEX_PENDING : 0) | scanner->pending_token;
    memcpy(buffer + sizeof(scanner->overflow), &state, sizeof(state));
    memcpy(buffer + SCOPE_HEADER_SIZE, scanner->flags, length);
    unsigned used_bits = (scanner->depth % 4) * 2;
    if (used_bits) buffer[SCOPE_HEADER_SIZE + length - 1] &= (1u << used_bits) - 1;

    // shortcut: if the bitmap does not fit, keep the await/yield flags; revisit for deeply nested async arrows.
    unsigned arrow_length = (scanner->depth + 7) / 8;
    unsigned available = SCOPE_BYTES - length;
    unsigned copied = arrow_length < available ? arrow_length : available;
    char *arrows = buffer + SCOPE_HEADER_SIZE + length;
    memcpy(arrows, scanner->async_arrows, copied);
    used_bits = scanner->depth % 8;
    if (used_bits && copied == arrow_length) arrows[copied - 1] &= (1u << used_bits) - 1;
    while (copied && !arrows[copied - 1]) copied--;
    return SCOPE_HEADER_SIZE + length + copied;
}

void tree_sitter_javascript_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    Scanner *scanner = payload;
    if (length < SCOPE_HEADER_SIZE || length > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) goto empty;

    uint16_t state;
    memcpy(&state, buffer + sizeof(scanner->overflow), sizeof(state));
    uint16_t depth = state & ~(ANNEX_PENDING | ASI_PENDING | ANNEX_PREFIX_PENDING | DECLARATION_PENDING);
    scanner->pending_token = state & (ASI_PENDING | ANNEX_PREFIX_PENDING | DECLARATION_PENDING);
    if (length == SCOPE_HEADER_SIZE + 1 && depth >= 1 && depth <= 4) {
        scanner->depth = depth;
        scanner->annex_pending = state & ANNEX_PENDING;
        memcpy(&scanner->overflow, buffer, sizeof(scanner->overflow));
        scanner->flags[0] = (uint8_t)buffer[SCOPE_HEADER_SIZE];
        scanner->async_arrows[0] = 0;
        return;
    }
    unsigned flag_length = (depth + 3u) / 4;
    if (depth > SCOPE_BYTES * 4 || length < SCOPE_HEADER_SIZE + flag_length) goto empty;
    unsigned arrow_length = (depth + 7u) / 8;
    unsigned copied = length - SCOPE_HEADER_SIZE - flag_length;
    if (copied > arrow_length) goto empty;

    scanner->depth = depth;
    scanner->annex_pending = state & ANNEX_PENDING;
    memcpy(&scanner->overflow, buffer, sizeof(scanner->overflow));
    memcpy(scanner->flags, buffer + SCOPE_HEADER_SIZE, flag_length);
    memcpy(scanner->async_arrows, buffer + SCOPE_HEADER_SIZE + flag_length, copied);
    memset(scanner->async_arrows + copied, 0, arrow_length - copied);
    return;

empty:
    scanner->depth = 0;
    scanner->pending_token = 0;
    scanner->overflow = 0;
    scanner->annex_pending = false;
}

static void enter_context(Scanner *scanner, unsigned flags) {
    if (scanner->depth == SCOPE_BYTES * 4) {
        scanner->overflow++;
        return;
    }
    unsigned index = scanner->depth++;
    unsigned shift = (index % 4) * 2;
    scanner->flags[index / 4] = (scanner->flags[index / 4] & ~(3u << shift)) | ((flags & 3u) << shift);
    unsigned bit = 1u << (index % 8);
    scanner->async_arrows[index / 8] = (scanner->async_arrows[index / 8] & ~bit) |
                                      ((flags & ASYNC_ARROW_CONTEXT) ? bit : 0);
}

static unsigned context_flags(const Scanner *scanner) {
    if (scanner->overflow) return AWAIT_CONTEXT | YIELD_CONTEXT;
    if (!scanner->depth) return AWAIT_CONTEXT;
    unsigned index = scanner->depth - 1;
    unsigned flags = (scanner->flags[index / 4] >> ((index % 4) * 2)) & 3u;
    if (scanner->async_arrows[index / 8] & (1u << (index % 8))) flags |= ASYNC_ARROW_CONTEXT;
    return flags;
}

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

static bool scan_template_chars(TSLexer *lexer) {
    lexer->result_symbol = TEMPLATE_CHARS;
    for (bool has_content = false;; has_content = true) {
        lexer->mark_end(lexer);
        // The end of the input, not a U+0000 in the template (both have lookahead 0).
        if (lexer->eof(lexer)) {
            return false;
        }
        switch (lexer->lookahead) {
            case '`':
            case '\\':
                return has_content;
            case '$':
                advance(lexer);
                if (lexer->lookahead == '{') {
                    return has_content;
                }
                break;
            default:
                advance(lexer);
        }
    }
}

// White space and line terminators as the grammar's `extras` regex has them (extras_character_set_1 in parser.c).
// Explicit, not iswspace: that differs between C runtimes (C locale, glibc, Windows UCRT).
static bool is_extra_space(int32_t c) {
    if ((uint32_t)c < 0x80) return (c >= '\t' && c <= '\r') || c == ' ';
    return c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200b) ||
           c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x2060 || c == 0x3000 || c == 0xfeff;
}

// Blank in a JSX text line: ASCII white space only (the C locale's iswspace). Any other character is text, as in Babel,
// which trims only spaces and tabs: U+00A0, U+3000, U+200B, U+FEFF and the others are content, not layout.
static bool is_jsx_space(int32_t c) { return (c >= '\t' && c <= '\r') || c == ' '; }

// ASCII, not iswdigit: that matches non-ASCII digits on some C runtimes.
static bool is_digit(int32_t c) { return c >= '0' && c <= '9'; }

typedef enum {
    ASI_NEXT_TOKEN,
    ASI_SLASH,
    ASI_MINUS,
    ASI_DOUBLE_MINUS,
    ASI_LESS_THAN,
    ASI_END,
    ASI_ANNEX,
    ASI_ANNEX_DEFERRED,
    ASI_ANNEX_OPEN_PREFIX,
} ASILookahead;

typedef struct {
    bool newline;
    bool comment;
    bool leading_non_cr_break;
    bool break_after_comment;
    bool non_cr_break_after_comment;
    bool can_defer_binding;
    bool line_comment;
    bool ends_at_block_comment;
    bool allow_inline_open;
    bool close_at_line_start;
} ASITrivia;

static bool is_line_terminator(int32_t c) {
    return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029;
}

typedef enum {
    RANGE_IGNORE,
    RANGE_BETWEEN_TOKENS,
    RANGE_STOP,
} RangePolicy;

static bool at_range_start(TSLexer *lexer, bool stop_at_range) {
    return stop_at_range && lexer->is_at_included_range_start(lexer);
}

static ASILookahead scan_annex_marker(TSLexer *lexer, bool stop_at_range) {
    if (lexer->lookahead == '<') {
        for (const char *c = "<!--"; *c; c++) {
            if (at_range_start(lexer, stop_at_range)) return ASI_END;
            if (lexer->lookahead != *c) return ASI_LESS_THAN;
            advance(lexer);
        }
        return ASI_ANNEX;
    }
    advance(lexer);
    if (at_range_start(lexer, stop_at_range)) return ASI_END;
    if (lexer->lookahead != '-') return ASI_MINUS;
    advance(lexer);
    if (at_range_start(lexer, stop_at_range)) return ASI_END;
    if (lexer->lookahead != '>') return ASI_DOUBLE_MINUS;
    advance(lexer);
    return ASI_ANNEX;
}

// The runtime sets lookahead to 0 at EOF, so the trivia loops call eof() only for a 0 lookahead.
static void scan_line_comment_body(TSLexer *lexer, bool stop_at_range, bool skip_body) {
    for (;;) {
        int32_t c = lexer->lookahead;
        if ((c == 0 && lexer->eof(lexer)) || at_range_start(lexer, stop_at_range) || is_line_terminator(c)) return;
        lexer->advance(lexer, skip_body);
    }
}

static bool finish_html_comment(TSLexer *lexer) {
    scan_line_comment_body(lexer, false, false);
    lexer->result_symbol = HTML_COMMENT;
    lexer->mark_end(lexer);
    return true;
}

// A line terminator inside a block comment counts as a line terminator between tokens (ECMA-262 12.4).
static ASILookahead scan_asi_trivia(TSLexer *lexer, ASITrivia *trivia, bool annex_comments, bool preserve_start,
                                   RangePolicy range, bool extras_only) {
    // A physical line start and a multiline block both permit a close marker after further blocks.
    bool close_allowed = annex_comments && (trivia->newline || trivia->close_at_line_start);
    bool stop_at_range = range == RANGE_STOP;
    bool break_since_comment = false;
    bool separated_close = false;
    for (;;) {
        int32_t c = lexer->lookahead;
        if ((c == 0 && lexer->eof(lexer)) || at_range_start(lexer, range != RANGE_IGNORE)) {
            return ASI_END;
        }
        if (is_extra_space(c)) {
            trivia->ends_at_block_comment = false;
            if (is_line_terminator(c)) {
                if (extras_only && trivia->comment) return ASI_NEXT_TOKEN;
                break_since_comment = true;
                close_allowed = annex_comments;
                separated_close = trivia->comment;
                trivia->newline = true;
                trivia->break_after_comment |= trivia->comment;
                // Keep the old comment attachment where CR counted only for declaration termination.
                trivia->leading_non_cr_break |= !trivia->comment && c != '\r';
                trivia->non_cr_break_after_comment |= trivia->comment && c != '\r';
            }
            lexer->advance(lexer, !preserve_start && !(close_allowed && trivia->comment));
        } else if (c == '-' && close_allowed) {
            ASILookahead next = scan_annex_marker(lexer, stop_at_range);
            return next == ASI_ANNEX && separated_close ? ASI_ANNEX_DEFERRED : next;
        } else if (c == '<' && annex_comments && (trivia->newline || trivia->allow_inline_open)) {
            ASILookahead next = scan_annex_marker(lexer, stop_at_range);
            if (next != ASI_ANNEX || !trivia->comment) return next;
            // The ordinary comment must be emitted first. A same-line open marker would lose its line break.
            return break_since_comment ? ASI_ANNEX_DEFERRED : ASI_ANNEX_OPEN_PREFIX;
        } else if (c != '/') {
            return ASI_NEXT_TOKEN;
        } else {
            // Without Annex B, callers always preserve the start.
            bool skip_block = !preserve_start && (trivia->comment && !close_allowed);
            lexer->advance(lexer, skip_block);
            if (at_range_start(lexer, stop_at_range)) return ASI_END;
            if (lexer->lookahead == '/') {
                if (extras_only) return ASI_NEXT_TOKEN;
                close_allowed = false;
                trivia->line_comment = true;
                lexer->advance(lexer, !preserve_start);
                scan_line_comment_body(lexer, stop_at_range, !preserve_start);
            } else if (lexer->lookahead == '*') {
                lexer->advance(lexer, skip_block);
                bool block_newline = false;
                while ((c = lexer->lookahead) != 0 || !lexer->eof(lexer)) {
                    if (at_range_start(lexer, stop_at_range)) return ASI_END;
                    lexer->advance(lexer, skip_block);
                    if (at_range_start(lexer, stop_at_range)) return ASI_END;
                    if (c == '*' && lexer->lookahead == '/') {
                        lexer->advance(lexer, skip_block);
                        break;
                    }
                    if (is_line_terminator(c)) {
                        block_newline = true;
                        trivia->non_cr_break_after_comment |= trivia->comment && c != '\r';
                    }
                }
                if (!trivia->comment) {
                    trivia->can_defer_binding = !block_newline && lexer->lookahead != '/';
                }
                trivia->ends_at_block_comment = true;
                trivia->newline |= block_newline;
                trivia->break_after_comment |= trivia->comment && block_newline;
                // Annex B includes the trailing close comment in this multiline comment production.
                if (block_newline && annex_comments) {
                    separated_close |= !close_allowed && trivia->comment;
                    close_allowed = true;
                }
            } else {
                return ASI_SLASH;
            }
            trivia->comment = true;
            break_since_comment = false;
        }
    }
}

static ASILookahead scan_past_annex(TSLexer *lexer, ASITrivia *trivia, RangePolicy range) {
    ASILookahead next;
    do {
        scan_line_comment_body(lexer, range == RANGE_STOP, false);
        ASITrivia after = {0};
        next = scan_asi_trivia(lexer, &after, true, false, range, false);
        trivia->newline |= after.newline;
    } while (next >= ASI_ANNEX);
    return next;
}

// The next character of an identifier name: ASCII letters and digits, `_`, `$`, `\` (an escape), and any other
// non-ASCII character that is not white space. ASCII comparisons, not isw*: those differ between C runtimes.
static bool is_identifier_part(int32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$' ||
           c == '\\' || (c > 0x7f && !is_extra_space(c));
}

static bool consume_word(TSLexer *lexer, const char *word, bool skip_word) {
    for (; *word; word++) {
        if (lexer->lookahead != *word) return false;
        lexer->advance(lexer, skip_word);
    }
    return true;
}

static bool starts_in_operator(TSLexer *lexer, bool skip_word) {
    if (!consume_word(lexer, "in", skip_word)) return false;
    return !is_identifier_part(lexer->lookahead) ||
           (consume_word(lexer, "stanceof", skip_word) && !is_identifier_part(lexer->lookahead));
}

// After a line terminator: does the token that starts at the lookahead get a semicolon inserted before it?
static bool semicolon_before_next_token(TSLexer *lexer, const bool *valid_symbols, bool declaration_end,
                                        bool defer_binding, int32_t next_char) {
    // Normal rows with BINDING_END or DECLARATION_END cannot also enable LOGICAL_OR.
    bool binding_end = valid_symbols[BINDING_END] || declaration_end;
    switch (next_char) {
        // A binding ends before a generator or computed member unless its prefix can still continue.
        case '*':
            return binding_end && !defer_binding &&
                   !valid_symbols[GENERATOR_METHOD_CONTINUES];
        case '[':
            return binding_end && !defer_binding && !valid_symbols[KEYWORD_CONTINUES];
        case '<':
            return binding_end && !defer_binding;

        case '(':
        case '`':
            return declaration_end && !defer_binding;
        case ',':
        case ':':
        case ';':
        case '%':
        case '>':
        case '=':
        case '?':
        case '^':
        case '|':
        case '&':
            return false;

        // Insert a semicolon before decimals literals but not otherwise.
        case '.':
            skip(lexer);
            return is_digit(lexer->lookahead);

        // A bare declaration ends before a unary sign, an expression can continue with a binary sign.
        case '+':
            skip(lexer);
            return lexer->lookahead == '+' || (declaration_end && !defer_binding);

        // Don't insert a semicolon before `!=`, but do insert one before a unary `!`.
        case '!':
            skip(lexer);
            return lexer->lookahead != '=';

        // Don't insert a semicolon before `in` or `instanceof`, but do insert one
        // before an identifier. A finished field cannot take them as operators: they name the next member.
        case 'i':
            return !starts_in_operator(lexer, true) ||
                   (valid_symbols[BINDING_END] && !valid_symbols[KEYWORD_CONTINUES] && !defer_binding);

        default:
            break;
    }

    return true;
}

static bool ends_before_next_token(TSLexer *lexer, const bool *valid_symbols, ASILookahead next, bool leaving_expression) {
    // The trivia scan has already consumed a '-' or '<' that starts no HTML-like comment.
    if (next == ASI_SLASH || next == ASI_MINUS || next == ASI_LESS_THAN) return valid_symbols[ARROW_FUNCTION_END];
    if (next != ASI_NEXT_TOKEN) return false;
    int32_t c = lexer->lookahead;
    // A block-bodied arrow is no operand of a call or a binary operator, so one of these on the next line starts a
    // new statement or member.
    return (valid_symbols[ARROW_FUNCTION_END] && (c == '`' || c == '[' || c == 'i' || c == '(' || c == '+' || c == '.' ||
                                                  c == '?' || (leaving_expression && c == '*'))) ||
           (valid_symbols[POSTFIX_UPDATE_END] && c == '`');
}

// The trivia scan can already have consumed the prefix of an operator.
static bool semicolon_before_lookahead(TSLexer *lexer, const bool *valid_symbols, ASILookahead next,
                                      bool declaration_end, bool defer_binding) {
    if (next == ASI_SLASH || next == ASI_MINUS || next == ASI_DOUBLE_MINUS) {
        return next == ASI_DOUBLE_MINUS || (declaration_end && !defer_binding);
    }
    int32_t next_char = next == ASI_LESS_THAN ? '<' : lexer->lookahead;
    return semicolon_before_next_token(lexer, valid_symbols, declaration_end, defer_binding, next_char);
}

// Keep the decision at the preceding token. The next scan emits the already classified extra.
static bool replay_annex(Scanner *scanner, TSLexer *lexer) {
    scanner->annex_pending = true;
    lexer->result_symbol = ANNEX_PREFIX;
    return true;
}

// Attach the lookahead decision to the subtree so it survives reuse.
static bool remember_lookahead(Scanner *scanner, TSLexer *lexer, uint16_t pending_token) {
    scanner->pending_token = pending_token;
    lexer->result_symbol = DECLARATION_END;
    return true;
}

// The only identifier-like tokens that can continue an await using expression here are binary operators.
static bool starts_using_binding(TSLexer *lexer) {
    if (!is_identifier_part(lexer->lookahead) || is_digit(lexer->lookahead)) return false;
    return !starts_in_operator(lexer, false);
}

// The end is marked before the trivia so the ordinary lexer still emits all extras.
static bool scan_await_using(const Scanner *scanner, TSLexer *lexer, const bool *valid_symbols,
                             bool newline, bool asi_for_identifier, bool annex) {
    if (!consume_word(lexer, "using", false)) return asi_for_identifier;
    if (is_identifier_part(lexer->lookahead)) return asi_for_identifier;
    if (newline && (scanner->depth || !valid_symbols[AUTOMATIC_SEMICOLON])) {
        lexer->result_symbol = AWAIT_OPERAND_CONTINUES;
        return valid_symbols[AWAIT_OPERAND_CONTINUES];
    }

    ASITrivia after_using = {0};
    ASILookahead next = scan_asi_trivia(lexer, &after_using, valid_symbols[HTML_COMMENT], false, RANGE_STOP, false);
    bool binding = next == ASI_NEXT_TOKEN && !after_using.newline && starts_using_binding(lexer);
    if (newline) {
        // Annex B needs the Script reading. Otherwise prefer await and let the parser try Script ASI.
        if (binding || annex || next >= ASI_ANNEX) return binding || asi_for_identifier;
        if (next == ASI_NEXT_TOKEN && !after_using.newline && lexer->lookahead == '=') {
            advance(lexer);
            // A bare arrow is not a unary operand of await.
            if (lexer->lookahead == '>') return true;
        }
        lexer->result_symbol = AWAIT_USING_ASI;
        return valid_symbols[AWAIT_USING_ASI];
    }
    lexer->result_symbol = AWAIT_USING;
    if (binding || (next == ASI_END && !lexer->eof(lexer))) return true;
    if (next < ASI_ANNEX) return false;
    // Keep the existing expression lookahead when an Annex B comment leads to a delimiter, which cannot bind.
    next = scan_past_annex(lexer, &after_using, RANGE_STOP);
    return next == ASI_NEXT_TOKEN && lexer->lookahead == ';';
}

static bool scan_automatic_semicolon(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, bool *try_ternary,
                                     bool *at_next_token) {
    lexer->result_symbol = AUTOMATIC_SEMICOLON;
    lexer->mark_end(lexer);

    // A visible ASCII token cannot start ASI trivia; an included-range boundary can still end a statement.
    int32_t c = lexer->lookahead;
    if (c > 0 && c < 0x80 && c != '/' && !(c == 'u' && valid_symbols[AWAIT_USING]) &&
        !is_extra_space(c) && !lexer->is_at_included_range_start(lexer)) {
        *at_next_token = true;
        *try_ternary = c == '?';
        return c == '}';
    }

    ASITrivia trivia = {0};
    ASILookahead next = scan_asi_trivia(lexer, &trivia, valid_symbols[HTML_COMMENT], false, RANGE_BETWEEN_TOKENS, false);
    *at_next_token = !trivia.comment && !trivia.newline && next == ASI_NEXT_TOKEN;
    *try_ternary = !trivia.comment && next == ASI_NEXT_TOKEN && lexer->lookahead == '?';
    // Reuse can skip the lexer state that allows || and defers ASI across trailing comments.
    // A reduced statement tail still allows await-using ASI, without the binding or keyword markers.
    bool reduced_expression = valid_symbols[AWAIT_USING_ASI] && !valid_symbols[DECLARATION_END] &&
                              !valid_symbols[BINDING_END] && !valid_symbols[CONTEXT_IDENTIFIER] &&
                              !valid_symbols[RESTRICTED_KEYWORD] && scanner->pending_token != DECLARATION_PENDING;
    bool defer_comments = valid_symbols[LOGICAL_OR] || reduced_expression;
    bool async_field = valid_symbols[RESTRICTED_KEYWORD] && valid_symbols[BINDING_END];
    bool restricted = valid_symbols[RESTRICTED_KEYWORD] && !async_field;
    bool annex = next >= ASI_ANNEX;
    if (annex) next = scan_past_annex(lexer, &trivia, RANGE_BETWEEN_TOKENS);
    if (valid_symbols[AWAIT_USING] && next == ASI_NEXT_TOKEN && lexer->lookahead == 'u') {
        *at_next_token = false;
        // ASI rows with AWAIT_USING also enable LOGICAL_OR and AWAIT_OPERAND_CONTINUES, with no restriction.
        bool asi_for_identifier = trivia.newline && (annex || trivia.leading_non_cr_break);
        return scan_await_using(scanner, lexer, valid_symbols, trivia.newline, asi_for_identifier, annex);
    }
    if (next == ASI_END) {
        if (!lexer->eof(lexer)) {
            // All ASI rows reaching here allow HTML_COMMENT and ANNEX_PREFIX.
            // A close comment at a range boundary can still lead to a sequence expression.
            if (!restricted) {
                ASITrivia after = {.newline = trivia.newline};
                next = scan_asi_trivia(lexer, &after, true, false, RANGE_IGNORE, false);
                if (next >= ASI_ANNEX && scan_past_annex(lexer, &after, RANGE_BETWEEN_TOKENS) == ASI_NEXT_TOKEN &&
                    lexer->lookahead == ',') {
                    return replay_annex(scanner, lexer);
                }
            }
            return true;
        }
        if (annex) return true;
        // A trailing comment can be lexed as an extra before the ordinary EOF insertion.
        bool defer_eof = !restricted && defer_comments && !trivia.leading_non_cr_break &&
                         (trivia.line_comment || trivia.ends_at_block_comment);
        return !defer_eof;
    }
    if (next == ASI_NEXT_TOKEN && lexer->lookahead == '}') {
        return true;
    }
    if (trivia.newline && ends_before_next_token(lexer, valid_symbols, next, false)) return true;
    if (!annex && !trivia.newline) return false;

    // After return, break and continue, a line terminator ends the statement unless a ';' follows.
    if (restricted) {
        return next != ASI_NEXT_TOKEN || lexer->lookahead != ';' || (annex && replay_annex(scanner, lexer));
    }
    if (annex) {
        return semicolon_before_lookahead(lexer, valid_symbols, next, valid_symbols[DECLARATION_END], false) ||
               replay_annex(scanner, lexer);
    }

    // Leave room for the await operand or for extras to consume a comment before the next scan.
    if (defer_comments && !trivia.leading_non_cr_break &&
        (trivia.break_after_comment || valid_symbols[AWAIT_OPERAND_CONTINUES])) {
        return false;
    }
    bool saved_declaration = scanner->pending_token == DECLARATION_PENDING;
    bool declaration_end = valid_symbols[DECLARATION_END] || saved_declaration;
    bool defer_binding = trivia.non_cr_break_after_comment && (trivia.leading_non_cr_break || trivia.can_defer_binding);
    // No async modifier precedes a line break, so the next line starts a member, even one named in.
    if (async_field && next == ASI_NEXT_TOKEN &&
        (lexer->lookahead == '*' || lexer->lookahead == '[' || lexer->lookahead == 'i')) {
        return true;
    }
    // Mark before any comments are shifted so they keep their original parent after reduction.
    bool remember_declaration = valid_symbols[DECLARATION_END] && !saved_declaration && trivia.comment;
    if (!semicolon_before_lookahead(lexer, valid_symbols, next, declaration_end,
                                    defer_binding && !remember_declaration)) return false;
    if (remember_declaration) return remember_lookahead(scanner, lexer, DECLARATION_PENDING);
    return true;
}

// A line break before an operand or '*' cannot be skipped, even where ASI is unavailable.
static bool scan_yield_operand(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    lexer->mark_end(lexer);
    ASITrivia trivia = {.allow_inline_open = true};
    ASILookahead next = scan_asi_trivia(lexer, &trivia, valid_symbols[HTML_COMMENT], false, RANGE_IGNORE, false);
    bool annex = next >= ASI_ANNEX;
    if (annex) next = scan_past_annex(lexer, &trivia, RANGE_IGNORE);
    if (next == ASI_NEXT_TOKEN) {
        int32_t c = lexer->lookahead;
        if (c == ';' || c == ',' || c == ':' || c == ')' || c == ']') {
            return annex && remember_lookahead(scanner, lexer, ANNEX_PREFIX_PENDING);
        }
    }
    if (next == ASI_END || (next == ASI_NEXT_TOKEN && lexer->lookahead == '}')) {
        lexer->result_symbol = AUTOMATIC_SEMICOLON;
        return valid_symbols[AUTOMATIC_SEMICOLON] || (annex && remember_lookahead(scanner, lexer, ANNEX_PREFIX_PENDING));
    }
    if (trivia.newline) {
        if (valid_symbols[AUTOMATIC_SEMICOLON]) {
            return remember_lookahead(scanner, lexer, ASI_PENDING);
        }
        lexer->result_symbol = YIELD_LINE_TERMINATOR;
        return true;
    }
    lexer->result_symbol = YIELD_OPERAND;
    return true;
}

static bool scan_ternary_qmark(TSLexer *lexer) {
    if (lexer->lookahead != '?') return false;
    advance(lexer);
    if (lexer->lookahead == '?') return false;

    lexer->mark_end(lexer);
    lexer->result_symbol = TERNARY_QMARK;
    if (lexer->lookahead != '.') return true;
    advance(lexer);
    return is_digit(lexer->lookahead);
}

// After an `&`: is what follows the rest of an HTML character reference
// (`&amp;`, `&#38;`, `&#x26;`), as the grammar's html_character_reference
// token defines it? Consumes the name or number either way.
// ASCII comparisons, not isw*: those match non-ASCII digits on some C runtimes.
static bool scan_character_reference_tail(TSLexer *lexer) {
    unsigned length = 0;
    if (lexer->lookahead == '#') {
        advance(lexer);
        if (lexer->lookahead == 'x' || lexer->lookahead == 'X') {
            advance(lexer);
            while (length < 6 && ((lexer->lookahead >= '0' && lexer->lookahead <= '9') ||
                                  (lexer->lookahead >= 'a' && lexer->lookahead <= 'f') ||
                                  (lexer->lookahead >= 'A' && lexer->lookahead <= 'F'))) {
                advance(lexer);
                length++;
            }
        } else {
            while (length < 5 && lexer->lookahead >= '0' && lexer->lookahead <= '9') {
                advance(lexer);
                length++;
            }
        }
    } else {
        while (length < 30 && ((lexer->lookahead >= 'a' && lexer->lookahead <= 'z') ||
                               (lexer->lookahead >= 'A' && lexer->lookahead <= 'Z'))) {
            advance(lexer);
            length++;
        }
    }
    return length > 0 && lexer->lookahead == ';';
}

static bool scan_jsx_attribute_string(TSLexer *lexer, bool double_quote) {
    int32_t quote = double_quote ? '"' : '\'';
    lexer->result_symbol = double_quote ? JSX_DOUBLE_STRING_FRAGMENT : JSX_SINGLE_STRING_FRAGMENT;
    bool has_text = false;

    while (lexer->lookahead != quote && (lexer->lookahead != 0 || !lexer->eof(lexer))) {
        if (lexer->lookahead == '&') {
            lexer->mark_end(lexer);
            advance(lexer);
            // Keep the trailing ampersand in its own fragment.
            if (has_text && lexer->lookahead == quote) return true;
            if (scan_character_reference_tail(lexer)) {
                if (!has_text) {
                    advance(lexer);
                    lexer->mark_end(lexer);
                    lexer->result_symbol = JSX_ATTRIBUTE_CHARACTER_REFERENCE;
                }
                return true;
            }
        } else {
            advance(lexer);
        }
        has_text = true;
    }

    lexer->mark_end(lexer);
    return has_text;
}

static bool scan_jsx_text(TSLexer *lexer) {
    bool saw_text = false;
    bool at_newline = false;

    lexer->result_symbol = JSX_TEXT;

    while (!lexer->eof(lexer) && lexer->lookahead != '<' && lexer->lookahead != '>' && lexer->lookahead != '{' &&
           lexer->lookahead != '}') {
        if (lexer->lookahead == '&') {
            // A character reference is its own token: the text ends before it.
            // A bare ampersand (`Shipping & Handling`) is text.
            lexer->mark_end(lexer);
            advance(lexer);
            if (scan_character_reference_tail(lexer)) {
                return saw_text;
            }
            saw_text = true;
            at_newline = false;
            continue;
        }
        if (lexer->lookahead == '\n') {
            at_newline = true;
        } else if (!at_newline || !is_jsx_space(lexer->lookahead)) {
            saw_text = true;
            at_newline = false;
        }

        advance(lexer);
    }

    lexer->mark_end(lexer);
    return saw_text;
}

// End 'static' before a comment-separated member or the legacy 'static get' token before a generator.
static bool scan_static_modifier(TSLexer *lexer) {
    if (!consume_word(lexer, "static", false)) return false;
    lexer->mark_end(lexer);
    if (!is_extra_space(lexer->lookahead) && lexer->lookahead != '/') return false;
    ASITrivia prefix = {0};
    if (scan_asi_trivia(lexer, &prefix, false, true, RANGE_BETWEEN_TOKENS, false) != ASI_NEXT_TOKEN) return false;

    lexer->result_symbol = STATIC_BEFORE_GET_FIELD;
    int32_t next_char = lexer->lookahead;
    if (prefix.comment && prefix.newline &&
        (is_identifier_part(next_char) || next_char == '#' || next_char == '[' || next_char == '*' ||
         next_char == '"' || next_char == '\'')) {
        return true;
    }
    if (!consume_word(lexer, "get", false)) return false;
    ASITrivia trivia = {0};
    ASILookahead next = scan_asi_trivia(lexer, &trivia, false, true, RANGE_BETWEEN_TOKENS, false);
    return next == ASI_NEXT_TOKEN && trivia.newline && lexer->lookahead == '*';
}

static bool scan_context_word(const Scanner *scanner, TSLexer *lexer, bool keyword) {
    unsigned flags = context_flags(scanner);
    const char *word = NULL;
    if (lexer->lookahead == 'a' && (keyword || !(flags & AWAIT_CONTEXT))) {
        word = "await";
    } else if (lexer->lookahead == 'y' && !(flags & YIELD_CONTEXT)) {
        word = "yield";
    }
    if (!word || !consume_word(lexer, word, false)) return false;
    if (is_identifier_part(lexer->lookahead)) return false;
    lexer->mark_end(lexer);
    lexer->result_symbol = keyword ? CONTEXT_AWAIT : CONTEXT_IDENTIFIER;
    return true;
}

static bool leave_context(Scanner *scanner, TSLexer *lexer, enum TokenType symbol) {
    if (scanner->overflow) scanner->overflow--;
    else if (scanner->depth) scanner->depth--;
    lexer->result_symbol = symbol;
    return true;
}

static bool at_concise_body_end(TSLexer *lexer) {
    switch (lexer->lookahead) {
        case ',':
        case ':':
        case ';':
        case ')':
        case ']':
        case '}':
            return true;
        default:
            return false;
    }
}

bool tree_sitter_javascript_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    Scanner *scanner = payload;
    if (valid_symbols[TEMPLATE_CHARS]) {
        if (valid_symbols[AUTOMATIC_SEMICOLON]) {
            // Recovery ignores an empty token that leaves the state unchanged; clearing the flag changes it.
            if (scanner->pending_token != ARROW_RECOVERY) return false;
            lexer->mark_end(lexer);
            ASITrivia trivia = {0};
            scan_asi_trivia(lexer, &trivia, false, false, RANGE_IGNORE, false);
            // A comment before the line break is lexed first; the next call starts after it.
            if (!trivia.newline || (trivia.comment && !trivia.leading_non_cr_break)) return false;
            scanner->pending_token = 0;
            lexer->result_symbol = AUTOMATIC_SEMICOLON;
            return true;
        }
        return scan_template_chars(lexer);
    }
    if (scanner->pending_token == ARROW_RECOVERY) scanner->pending_token = 0;

    if (scanner->pending_token) {
        if (scanner->pending_token == ASI_PENDING && valid_symbols[AUTOMATIC_SEMICOLON]) {
            scanner->pending_token = 0;
            lexer->mark_end(lexer);
            lexer->result_symbol = AUTOMATIC_SEMICOLON;
            return true;
        }
        if (scanner->pending_token == ANNEX_PREFIX_PENDING && valid_symbols[ANNEX_PREFIX]) {
            scanner->pending_token = 0;
            lexer->mark_end(lexer);
            return replay_annex(scanner, lexer);
        }
    }

    // Quoted JSX attributes treat Annex B markers and NUL as text.
    if (valid_symbols[JSX_ATTRIBUTE_CHARACTER_REFERENCE]) {
        return scan_jsx_attribute_string(lexer, valid_symbols[JSX_DOUBLE_STRING_FRAGMENT]);
    }

    // Every external lexing row that can reach here enables HTML_COMMENT.
    if (scanner->annex_pending &&
        !valid_symbols[ESCAPE_SEQUENCE] && !valid_symbols[REGEX_PATTERN]) {
        ASITrivia trivia = {.allow_inline_open = true};
        // Replay can start at a range boundary or reach it before the comment.
        if (scan_asi_trivia(lexer, &trivia, true, false, RANGE_IGNORE, true) != ASI_ANNEX) return false;
        scanner->annex_pending = false;
        return finish_html_comment(lexer);
    }

    if (valid_symbols[JSX_TEXT] && scan_jsx_text(lexer)) {
        return true;
    }

    if (valid_symbols[LEAVE_CONTEXT]) {
        lexer->mark_end(lexer);
        return leave_context(scanner, lexer, LEAVE_CONTEXT);
    }

    // A block-bodied arrow is no operand: on its line only a token that can follow an assignment expression ends it.
    if (valid_symbols[LEAVE_ARROW_BODY]) {
        lexer->mark_end(lexer);
        ASITrivia trivia = {0};
        ASILookahead next = scan_asi_trivia(lexer, &trivia, valid_symbols[HTML_COMMENT], false, RANGE_IGNORE, false);
        if (trivia.newline || next == ASI_END || (next == ASI_NEXT_TOKEN && at_concise_body_end(lexer))) {
            return leave_context(scanner, lexer, LEAVE_ARROW_BODY);
        }
        // Recovery from this error may end the statement at the next line break.
        scanner->pending_token = ARROW_RECOVERY;
        lexer->result_symbol = ARROW_BODY_OPERAND;
        return true;
    }

    // An arrow body that starts with '{' is a block, never a concise body holding an object.
    if (valid_symbols[ENTER_PLAIN_EXPRESSION] || valid_symbols[ENTER_ASYNC_ARROW] ||
        valid_symbols[ENTER_ARROW_BLOCK] || valid_symbols[ENTER_ASYNC_ARROW_BLOCK]) {
        bool async = valid_symbols[ENTER_ASYNC_ARROW] || valid_symbols[ENTER_ASYNC_ARROW_BLOCK];
        lexer->mark_end(lexer);
        unsigned flags = async ? AWAIT_CONTEXT : 0;
        bool block = false;
        if (async || valid_symbols[ENTER_ARROW_BLOCK]) {
            ASITrivia trivia = {.allow_inline_open = true};
            ASILookahead next = scan_asi_trivia(lexer, &trivia, valid_symbols[HTML_COMMENT], true, RANGE_IGNORE, false);
            if (next >= ASI_ANNEX) next = scan_past_annex(lexer, &trivia, RANGE_IGNORE);
            block = next == ASI_NEXT_TOKEN && lexer->lookahead == '{';
            if (async && !block) flags |= ASYNC_ARROW_CONTEXT;
        }
        unsigned token = async ? (block ? ENTER_ASYNC_ARROW_BLOCK : ENTER_ASYNC_ARROW)
                               : (block ? ENTER_ARROW_BLOCK : ENTER_PLAIN_EXPRESSION);
        if (!valid_symbols[token]) token = async ? ENTER_ASYNC_ARROW : ENTER_PLAIN_EXPRESSION;
        enter_context(scanner, flags);
        lexer->result_symbol = token;
        return true;
    }

    if (valid_symbols[YIELD_OPERAND]) {
        return scan_yield_operand(scanner, lexer, valid_symbols);
    }

    if (valid_symbols[LEAVE_CONCISE_BODY]) {
        // Keep the body end at the previous token and look past an included-range boundary.
        lexer->mark_end(lexer);
        ASITrivia trivia = {0};
        ASILookahead next = scan_asi_trivia(lexer, &trivia, valid_symbols[HTML_COMMENT], false, RANGE_IGNORE, false);
        bool annex = next >= ASI_ANNEX;
        if (annex) next = scan_past_annex(lexer, &trivia, RANGE_IGNORE);
        if (next == ASI_END || (next == ASI_NEXT_TOKEN && at_concise_body_end(lexer)) ||
            (trivia.newline && (ends_before_next_token(lexer, valid_symbols, next, true) ||
                                semicolon_before_lookahead(lexer, valid_symbols, next, false, false)))) {
            return leave_context(scanner, lexer, LEAVE_CONCISE_BODY);
        }
        if (annex) return replay_annex(scanner, lexer);
        if (trivia.comment || next != ASI_NEXT_TOKEN) return false;
        // LEAVE_CONCISE_BODY rows also enable TERNARY_QMARK.
        if (lexer->lookahead == '?') return scan_ternary_qmark(lexer);
        if (trivia.newline) return false;
    } else if (valid_symbols[AUTOMATIC_SEMICOLON]) {
        bool try_ternary = false;
        bool at_next_token = false;
        if (scan_automatic_semicolon(scanner, lexer, valid_symbols, &try_ternary, &at_next_token)) {
            if (scanner->pending_token == DECLARATION_PENDING && lexer->result_symbol != DECLARATION_END) {
                scanner->pending_token = 0;
            }
            return true;
        }
        if (try_ternary && valid_symbols[TERNARY_QMARK]) return scan_ternary_qmark(lexer);
        if (!at_next_token) return false;
    } else {
        lexer->mark_end(lexer);
    }

    if (valid_symbols[AWAIT_USING] && !valid_symbols[AUTOMATIC_SEMICOLON]) {
        ASITrivia trivia = {0};
        ASILookahead next = scan_asi_trivia(lexer, &trivia, valid_symbols[HTML_COMMENT], false, RANGE_STOP, false);
        bool annex = next >= ASI_ANNEX;
        if (annex) next = scan_past_annex(lexer, &trivia, RANGE_STOP);
        if (next == ASI_NEXT_TOKEN && lexer->lookahead == 'u') {
            return scan_await_using(scanner, lexer, valid_symbols, trivia.newline, false, annex) ||
                   (annex && replay_annex(scanner, lexer));
        }
        // With no using operand, leave the top-level identifier alternative to its ordinary lexer.
        if (annex) return scanner->depth && replay_annex(scanner, lexer);
        if (next == ASI_END && !lexer->eof(lexer)) {
            lexer->result_symbol = AWAIT_USING;
            return true;
        }
        // Ordinary comments must be emitted before we scan a contextual identifier.
        if (trivia.comment || next != ASI_NEXT_TOKEN) return false;
    }

    bool enter = valid_symbols[ENTER_STATIC_BLOCK] || valid_symbols[ENTER_PLAIN] || valid_symbols[ENTER_AWAIT] ||
                 valid_symbols[ENTER_YIELD] || valid_symbols[ENTER_BOTH];
    bool context = enter || valid_symbols[CONTEXT_IDENTIFIER];
    // Context, ternary and static-field rows also take this whitespace scan.
    bool html = !valid_symbols[ESCAPE_SEQUENCE] && !valid_symbols[REGEX_PATTERN];
    bool line_start = false;
    bool first_column = false;
    if (html) {
        int32_t c = lexer->lookahead;
        bool space = is_extra_space(c);
        first_column = (c == '/' || space) && lexer->is_at_included_range_start(lexer) &&
                       lexer->get_column(lexer) == 0;
        while (space) {
            line_start |= is_line_terminator(c);
            skip(lexer);
            c = lexer->lookahead;
            space = is_extra_space(c);
        }
    }
    if (enter) {
        unsigned token = ENTER_PLAIN_EXPRESSION;
        if (valid_symbols[ENTER_STATIC_BLOCK] && lexer->lookahead == '{') {
            token = ENTER_STATIC_BLOCK;
        } else if (lexer->lookahead == '(') {
            for (token = ENTER_PLAIN; token < ENTER_PLAIN_EXPRESSION && !valid_symbols[token]; token++) {}
        }

        if (token != ENTER_PLAIN_EXPRESSION) {
            enter_context(scanner, token == ENTER_STATIC_BLOCK ? AWAIT_CONTEXT : token - ENTER_PLAIN);
            lexer->result_symbol = token;
            return true;
        }
    }

    if (lexer->lookahead == 'a' && valid_symbols[CONTEXT_AWAIT] && (context_flags(scanner) & ASYNC_ARROW_CONTEXT)) {
        return scan_context_word(scanner, lexer, true);
    }
    if (valid_symbols[CONTEXT_IDENTIFIER] && (lexer->lookahead == 'a' || lexer->lookahead == 'y')) {
        return scan_context_word(scanner, lexer, false);
    }

    if (html) {
        int32_t c = lexer->lookahead;
        bool html_line_start = line_start && !context;
        // ASI would already have consumed a leading break, so line_start excludes ASI here.
        // Inside an async scope, a for head can reach an open comment without going through ASI.
        bool async_open = line_start && c == '<' && !enter &&
                          scanner->depth && (context_flags(scanner) & AWAIT_CONTEXT);
        if ((c == '-' || c == '<') && (html_line_start || async_open || !valid_symbols[LOGICAL_OR])) {
            return scan_annex_marker(lexer, false) == ASI_ANNEX && finish_html_comment(lexer);
        }
        if (c == '/') {
            ASITrivia trivia = {.newline = html_line_start, .close_at_line_start = line_start || first_column};
            ASILookahead next = scan_asi_trivia(lexer, &trivia, true, false, RANGE_IGNORE, true);
            if (next == ASI_ANNEX) return finish_html_comment(lexer);
            return next == ASI_ANNEX_OPEN_PREFIX && replay_annex(scanner, lexer);
        }
    }

    if (valid_symbols[TERNARY_QMARK]) {
        return scan_ternary_qmark(lexer);
    }

    // STATIC_BEFORE_GET_FIELD rows have already skipped space and exclude LOGICAL_OR.
    if (valid_symbols[STATIC_BEFORE_GET_FIELD]) {
        if (lexer->lookahead == 's') return scan_static_modifier(lexer);
    }

    return false;
}
