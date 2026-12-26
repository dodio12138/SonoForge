#include "sonoforge/json.hpp"
#include "test_framework.hpp"

using namespace sonoforge;

TEST(json_parses_all_value_types) {
    auto v = parse_json(R"({"a": 1, "b": -2.5e3, "c": "x\u00e9\n", "d": [true, false, null], "e": {}})");
    REQUIRE(v.has_value());
    CHECK(v->find("a")->is_integer());
    CHECK_EQ(v->find("a")->as_int(), 1);
    CHECK(!v->find("b")->is_integer());
    CHECK_NEAR(v->find("b")->as_double(), -2500.0, 0.0);
    CHECK_EQ(v->find("c")->as_string(), std::string("x\xc3\xa9\n"));
    CHECK_EQ(v->find("d")->size(), 3u);
    CHECK(v->find("e")->is_object());
}

TEST(json_dump_round_trip_preserves_values_and_key_order) {
    const char* text = R"({"z": 1, "a": [1.5, 2, "s"], "m": {"k": 0.1, "j": null}})";
    auto v = parse_json(text);
    REQUIRE(v.has_value());
    auto again = parse_json(v->dump(2));
    REQUIRE(again.has_value());
    CHECK(*v == *again);
    CHECK_EQ(again->as_object().front().first, std::string("z"));
    CHECK_EQ(v->dump(-1), again->dump(-1));
    // Floats keep a decimal point, integers do not.
    CHECK_EQ(Json(1.0).dump(), std::string("1.0"));
    CHECK_EQ(Json(int64_t{1}).dump(), std::string("1"));
    CHECK_EQ(Json(0.1).dump(), std::string("0.1"));
}

TEST(json_rejects_invalid_documents) {
    const char* bad[] = {
        "{\"a\": 1,}",          // trailing comma
        "[1, 2,]",              // trailing comma
        "// comment\n{}",       // comments
        "{\"a\": NaN}",         // NaN
        "{\"a\": Infinity}",    // Infinity
        "{\"a\": 1e999}",       // overflow to inf
        "{\"a\": 01}",          // leading zero
        "{\"a\": 1, \"a\": 2}", // duplicate key
        "\"tab\tinside\"",      // raw control char
        "{\"a\": \"\\ud800\"}", // lone surrogate
        "",                      // empty
        "{} {}",                 // trailing data
    };
    for (const char* text : bad) {
        JsonParseError err;
        auto v = parse_json(text, &err);
        if (v.has_value()) sf_test::report(__FILE__, __LINE__, std::string("accepted invalid JSON: ") + text);
        CHECK(!err.message.empty());
    }
}

TEST(json_error_reports_line_and_column) {
    JsonParseError err;
    auto v = parse_json("{\n  \"a\": 1,\n  \"b\": tru\n}", &err);
    CHECK(!v.has_value());
    CHECK_EQ(err.line, 3u);
    CHECK_EQ(err.column, 8u);
}

TEST(json_surrogate_pairs_decode_to_utf8) {
    auto v = parse_json(R"("\ud83d\udd0a")");
    REQUIRE(v.has_value());
    CHECK_EQ(v->as_string(), std::string("\xf0\x9f\x94\x8a"));
}

TEST(json_large_integers) {
    auto v = parse_json("[9007199254740993, 18446744073709551615]");
    REQUIRE(v.has_value());
    CHECK(v->as_array()[0].is_integer());
    CHECK_EQ(v->as_array()[0].as_int(), int64_t{9007199254740993});
    CHECK(!v->as_array()[1].is_integer());  // > int64 max: stored as double
}

SF_TEST_MAIN()
