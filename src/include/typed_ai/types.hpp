#pragma once

#include "duckdb.hpp"
#include "typed_ai/image.hpp"

namespace duckdb {
namespace typed_ai {

//! The three kinds of question every decision provider answers, BOX (where is it in a photo, Jev only), and the two
//! that chat models write: TEXT (free text) and FILL (named, typed fields).
enum class Kind : uint8_t { YES_NO, PICK, SCORE, BOX, TEXT, FILL };

//! The kind as users see it in typed_ask and typed_log().
const char *KindName(Kind kind);

//! One typed question, in typed_ai's own provider-neutral shape.
struct Question {
	Kind kind = Kind::YES_NO;
	string text;
	//! Options for PICK, ordered levels for SCORE.
	vector<string> options;
	//! Optional JSON object: {"true": .., "false": ..} for YES_NO, {option: description} for PICK.
	string criteria_json;
	//! Pictures that define PICK options; criteria_json names each by its ref.
	vector<Photo> photos;
	//! FILL: the struct to return. Field names and types reach the model.
	LogicalType fields;
	//! TEXT and FILL: the longest answer allowed.
	idx_t max_output_tokens = 0;
	//! FILL: 0 for the first reading of a row; typed_fill_agreed reads it again as 1 and 2.
	idx_t reading = 0;

	bool Writes() const {
		return kind == Kind::TEXT || kind == Kind::FILL;
	}
	//! Stable text that identifies the question, used in the cache key.
	string Key() const;
};

//! One row to judge: the input and the question asked about it.
struct Item {
	Item(string input, const Question *question)
	    : shared_input(make_shared_ptr<string>(std::move(input))), question(question) {
	}
	//! Another question about the same row; the row's text and photos are shared, not copied.
	Item(const Item &same_row, const Question *question) : Item(same_row) {
		this->question = question;
	}
	//! Text or JSON. A photo in it appears as its ref.
	const string &Input() const {
		return *shared_input;
	}
	bool SameInput(const Item &other) const {
		return shared_input == other.shared_input || Input() == other.Input();
	}

	shared_ptr<string> shared_input;
	const Question *question;
	vector<Photo> photos;
	//! The profile that failed this row before, for the log; null for the first choice.
	const string *backup_of = nullptr;

	bool HasPhotos() const {
		return !photos.empty() || !question->photos.empty();
	}
};

//! For each item, the number of its input, counting different inputs from 0 in order of appearance: items with the
//! same number are questions about the same row, which a request can carry once.
vector<idx_t> NumberInputs(const vector<Item> &items);

//! A provider's answer to one item. `error` is empty on success.
struct Answer {
	//! YES_NO: probability of yes. SCORE: probability-weighted level. PICK: probability of `choice`.
	double value = 0;
	//! PICK: the option. TEXT: what the model wrote. FILL: its JSON, already checked against the fields.
	string choice;
	//! Probability per option or level, in the question's order. Empty for YES_NO.
	vector<double> probabilities;
	//! -1 when the provider reports none.
	double confidence = -1;
	//! BOX: the edges, as fractions of the photo's width (left, right) and height (top, bottom).
	double left = 0, top = 0, right = 0, bottom = 0;
	string model;
	bool calibrated = false;
	//! With `error`: this row was refused or its service is down, so another AI may still answer it.
	bool try_next = false;
	const char *confidence_means = "none";
	//! Never quotes the row or the answer: it goes to the log.
	string error;

	string ToJson(const Question &question) const;
};

struct Usage {
	idx_t input_tokens = 0;
	idx_t output_tokens = 0;
};

//! US dollars per million tokens. Negative means unknown.
struct Price {
	Price() : in(-1), out(-1) {
	}
	Price(double in, double out) : in(in), out(out) {
	}
	double in;
	double out;

	bool Known() const {
		return in >= 0 && out >= 0;
	}
	double Cost(const Usage &usage) const {
		return (double(usage.input_tokens) * in + double(usage.output_tokens) * out) / 1e6;
	}
};

//! What a provider can do. Functions check these before any call.
struct Capabilities {
	//! Above 1, the provider also takes several questions about one row in a request.
	idx_t max_rows_per_request;
	idx_t max_options;
	idx_t max_levels;
	bool calibrated;
	//! Fixed input tokens each request adds on top of the rows, for the cost estimate.
	idx_t overhead_tokens_per_request;
	//! Takes photos as a row's input.
	bool photo_input;
	//! Takes pictures as typed_pick options.
	bool picture_options;
	//! Answers typed_box.
	bool box;
	//! What the provider's "confidence" number means: "spread" (how bunched the odds are), "chance_correct",
	//! "unknown" (not documented), or "none". They are not comparable.
	const char *confidence_means;
	//! Answers typed_text and typed_fill, photos included when the model itself reads them. Last, so providers that
	//! only decide can leave it out.
	bool writes;
};

//! Everything needed to talk to one provider. Built from a DuckDB secret.
struct Profile {
	string name;
	string provider;
	string model;
	string url;
	string api_key;
	Price price;
	//! typed_long_rows: ask Jev for its long-context mode when one row may need it.
	bool long_rows = false;
};

struct HttpCall {
	string url;
	vector<pair<string, string>> headers;
	string body;
};

} // namespace typed_ai
} // namespace duckdb
