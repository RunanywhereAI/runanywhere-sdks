/**
 * @file simple_tokenizer_test.cpp
 * @brief Unit tests for the word split of the ONNX embedding tokenizer
 *
 * The expected words are what the Hugging Face tokenizer of all-MiniLM-L6-v2
 * produces.
 */

#include "bert_word_split.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace runanywhere::rag {

using Words = std::vector<std::string>;

TEST(BertWordSplit, PunctuationMarksAreWords) {
    EXPECT_EQ(bert::split_words("Hello, World! It's v2.0"),
              (Words{"hello", ",", "world", "!", "it", "'", "s", "v2", ".", "0"}));
    EXPECT_EQ(bert::split_words("“Refund” – 30 days"),
              (Words{"“", "refund", "”", "–", "30", "days"}));
}

TEST(BertWordSplit, AccentsAreDropped) {
    EXPECT_EQ(bert::split_words("Café Zürich, Łódź"), (Words{"cafe", "zurich", ",", "łodz"}));
    EXPECT_EQ(bert::split_words("Cafe\u0301"), (Words{"cafe"}));
    EXPECT_EQ(bert::split_words("Tiếng Việt"), (Words{"tieng", "viet"}));
}

TEST(BertWordSplit, OtherScriptsAreKept) {
    EXPECT_EQ(bert::split_words("退款政策。"), (Words{"退", "款", "政", "策", "。"}));
    EXPECT_EQ(bert::split_words("Возврат Ёлки"), (Words{"возврат", "елки"}));
    EXPECT_EQ(bert::split_words("Στην Αθήνα"), (Words{"στην", "αθηνα"}));
    EXPECT_EQ(bert::split_words("ガイド ぱ"), (Words{"カイト", "は"}));
    EXPECT_EQ(bert::split_words("환불"), (Words{"\u1112\u116A\u11AB\u1107\u116E\u11AF"}));
    EXPECT_EQ(bert::split_words("إلى"), (Words{"الى"}));
    EXPECT_EQ(bert::split_words("जोड़ें"), (Words{"जोड"}));
}

TEST(BertWordSplit, BytesThatAreNotUtf8AreSkipped) {
    EXPECT_EQ(bert::split_words("a\xFF"
                                "b \xE9\x80"),
              (Words{"ab"}));
    EXPECT_TRUE(bert::split_words("").empty());
}

}  // namespace runanywhere::rag
