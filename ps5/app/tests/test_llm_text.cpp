// Host test for the parts of sd.cpp's text generation that need no model
// (patches/sdcpp/0092, src/llm_generate.h): the Qwen chat form, whole UTF-8
// characters out of tokens that split them, the sampling, the fixed input
// length, and the tokenizer's byte decode.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "llm_generate.h"

#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "tokenizers/qwen2_tokenizer.h"

namespace {

int failures = 0;

void check(bool ok, const std::string & what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    }
}

using sd::llm_text::chat_prompt;
using sd::llm_text::fixed_input_length;
using sd::llm_text::sample_token;
using sd::llm_text::utf8_complete_prefix;
using sd::llm_text::utf8_sanitize;

void test_chat_prompt() {
    const std::vector<std::pair<std::string, std::string>> m = { { "system", "S" }, { "user", "a cat" } };
    check(chat_prompt(m, false) ==
              "<|im_start|>system\nS<|im_end|>\n<|im_start|>user\na cat<|im_end|>\n<|im_start|>assistant\n",
          "chat form without a think block");
    check(chat_prompt(m, true) ==
              "<|im_start|>system\nS<|im_end|>\n<|im_start|>user\na cat<|im_end|>\n<|im_start|>assistant\n"
              "<think>\n\n</think>\n\n",
          "chat form with an empty think block");
}

void test_utf8() {
    const std::string cat = "\xE7\x8C\xAB";  // U+732B, three bytes
    check(utf8_complete_prefix("") == 0, "empty");
    check(utf8_complete_prefix("abc") == 3, "ASCII is whole");
    check(utf8_complete_prefix("caf\xC3") == 3, "a two-byte character cut after its lead byte");
    check(utf8_complete_prefix("caf\xC3\xA9") == 5, "a whole two-byte character");
    check(utf8_complete_prefix("a" + cat.substr(0, 2)) == 1, "a three-byte character cut after two");
    check(utf8_complete_prefix("a" + cat) == 4, "a whole three-byte character");
    check(utf8_complete_prefix("a\xF0\x9F\x98") == 1, "a four-byte character cut after three");
    check(utf8_complete_prefix("a\xF0\x9F\x98\x80") == 5, "a whole four-byte character");
    check(utf8_complete_prefix("a\x80") == 2, "a stray continuation byte is passed on");

    check(utf8_sanitize("caf\xC3\xA9 " + cat) == "caf\xC3\xA9 " + cat, "valid text stays");
    check(utf8_sanitize("a\xFF" "b") == "a\xEF\xBF\xBD" "b", "an invalid byte becomes U+FFFD");
    check(utf8_sanitize("a\xC3") == "a\xEF\xBF\xBD", "a cut character at the end becomes U+FFFD");
    check(utf8_sanitize("\xC0\x80") == "\xEF\xBF\xBD\xEF\xBF\xBD", "an overlong form is invalid");
    check(utf8_sanitize("\xED\xA0\x80") == "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD", "a surrogate is invalid");
}

void test_sampling() {
    std::mt19937 rng(1);
    std::vector<float> logits = { 0.f, 3.f, 1.f, 2.f, 100.f };
    check(sample_token(logits, 5, 0.f, 1.f, rng) == 4, "greedy takes the largest");
    check(sample_token(logits, 4, 0.f, 1.f, rng) == 1, "ids past valid are never taken");
    bool only_top = true;
    for (int i = 0; i < 200; ++i) {
        only_top = only_top && sample_token(logits, 4, 0.7f, 0.01f, rng) == 1;
    }
    check(only_top, "a tiny top_p keeps only the most likely token");
    int seen[4] = {};
    for (int i = 0; i < 2000; ++i) {
        seen[sample_token(logits, 4, 1.f, 1.f, rng)]++;
    }
    check(seen[1] > seen[3] && seen[3] > seen[2] && seen[2] > seen[0], "sampling follows the probabilities");
    std::mt19937 a(7), b(7);
    bool same = true;
    for (int i = 0; i < 50; ++i) {
        same = same && sample_token(logits, 4, 0.9f, 0.9f, a) == sample_token(logits, 4, 0.9f, 0.9f, b);
    }
    check(same, "one seed gives one sequence");
}

void test_fixed_length() {
    check(fixed_input_length(61, 120) == 192, "61 + 120 rounds up to 192");
    check(fixed_input_length(64, 0) == 64, "a multiple of 64 stays");
    check(fixed_input_length(1, 1) == 64, "at least 64");
}

void test_tokenizer() {
    Qwen2Tokenizer tok;
    check(tok.is_byte_level(), "Qwen's tokenizer is byte level");
    check(tok.token_id("<|im_start|>") == 151644 && tok.token_id("<|im_end|>") == 151645 &&
              tok.token_id("<|endoftext|>") == 151643,
          "the chat tokens");
    check(tok.token_id("no such token here") == -1, "an unknown token");
    const int end = tok.token_table_end();
    check(end > 151645 && end <= 151936, "the table ends past the chat tokens, within the embedding");
    std::string out;
    check(!tok.append_token_bytes(151645, out) && out.empty(), "a special token gives no bytes");
    check(!tok.append_token_bytes(end + 10, out) && out.empty(), "an id past the table gives no bytes");

    const std::string text = "Caf\xC3\xA9, na\xC3\xAFve \xE7\x8C\xAB on a roof \xF0\x9F\x90\x88!";
    std::vector<int> ids;
    check(tok.encode(text, ids) && !ids.empty(), "encode");
    std::string bytes, streamed;
    size_t sent = 0;
    bool whole  = true;
    for (int id : ids) {
        tok.append_token_bytes(id, bytes);
        const size_t cut = utf8_complete_prefix(bytes);
        const std::string piece = bytes.substr(sent, cut - sent);
        whole = whole && utf8_sanitize(piece) == piece;  // every piece is valid UTF-8 by itself
        streamed += piece;
        sent = cut;
    }
    streamed += bytes.substr(sent);
    check(bytes == text, "the bytes of the tokens are the text");
    check(streamed == text && whole, "whole characters in every piece, the text in the end");
}

}  // namespace

int main() {
    test_chat_prompt();
    test_utf8();
    test_sampling();
    test_fixed_length();
    test_tokenizer();
    if (failures == 0) {
        std::printf("llm_text: all passed\n");
    }
    return failures == 0 ? 0 : 1;
}
