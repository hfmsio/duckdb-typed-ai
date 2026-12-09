// Google Gemini Decisions API: POST /v1beta/decisions with one `input` and named typed questions.
// https://aistudio.google.com/docs/decisions-api
#include "typed_ai/json.hpp"
#include "typed_ai/provider.hpp"

#include "duckdb/common/types/blob.hpp"

namespace duckdb {
namespace typed_ai {

namespace {

// Inline data is at most 100 MB a request, and a photo grows by a third when sent as text.
constexpr idx_t MAX_REQUEST_PHOTO_BYTES = idx_t(70) * 1024 * 1024;
//! Google publishes no per-photo count, so this errs high; real bills then correct the estimate.
constexpr idx_t TOKENS_PER_PHOTO = 1200;

void AddTextBlock(JsonWriter &w, yyjson_mut_val *blocks, const string &text) {
	auto block = yyjson_mut_obj(w.doc);
	yyjson_mut_obj_add_str(w.doc, block, "type", "text");
	yyjson_mut_obj_add(block, w.Str("text"), w.Str(text));
	yyjson_mut_arr_append(blocks, block);
}

//! Text alone is a string. With photos: the row's text, then each photo after the name the text calls it by.
yyjson_mut_val *InputValue(JsonWriter &w, const Item &item) {
	if (item.photos.empty()) {
		return w.Str(item.input);
	}
	auto blocks = yyjson_mut_arr(w.doc);
	bool only_photo = item.photos.size() == 1 && item.input == item.photos[0].ref;
	if (!only_photo) {
		AddTextBlock(w, blocks, item.input);
	}
	for (auto &photo : item.photos) {
		if (!only_photo) {
			AddTextBlock(w, blocks, "\n" + photo.ref + ":");
		}
		auto block = yyjson_mut_obj(w.doc);
		yyjson_mut_obj_add_str(w.doc, block, "type", "image");
		yyjson_mut_obj_add(block, w.Str("data"), w.Str(Base64Of(photo)));
		yyjson_mut_obj_add(block, w.Str("mime_type"), w.Str(MimeTypeOf(photo)));
		yyjson_mut_arr_append(blocks, block);
	}
	return blocks;
}

yyjson_mut_val *QuestionJson(JsonWriter &w, const Question &q) {
	auto obj = yyjson_mut_obj(w.doc);
	static const char *types[] = {"noul", "choice", "score"};
	yyjson_mut_obj_add_str(w.doc, obj, "type", types[uint8_t(q.kind)]);
	yyjson_mut_obj_add(obj, w.Str("instructions"), w.Str(q.text));

	JsonDoc given(q.criteria_json.empty() ? "{}" : q.criteria_json);
	auto describe = [&](const string &key) {
		return w.Str(GetString(given.Root(), key.c_str()));
	};
	if (q.kind == Kind::YES_NO) {
		if (!q.criteria_json.empty()) {
			auto criteria = yyjson_mut_obj(w.doc);
			yyjson_mut_obj_add(criteria, w.Str("true_description"), describe("true"));
			yyjson_mut_obj_add(criteria, w.Str("false_description"), describe("false"));
			yyjson_mut_obj_add_val(w.doc, obj, "criteria", criteria);
		}
	} else if (q.kind == Kind::PICK) {
		auto criteria = yyjson_mut_obj(w.doc);
		for (auto &option : q.options) {
			yyjson_mut_obj_add(criteria, w.Str(option), describe(option));
		}
		yyjson_mut_obj_add_val(w.doc, obj, "criteria", criteria);
	} else {
		auto levels = yyjson_mut_arr(w.doc);
		for (auto &level : q.options) {
			// A level is one string here, so its description joins it.
			auto description = GetString(given.Root(), level.c_str());
			yyjson_mut_arr_append(levels, w.Str(description.empty() ? level : level + ": " + description));
		}
		yyjson_mut_obj_add_val(w.doc, obj, "criteria", levels);
	}
	return obj;
}

class GeminiProvider : public Provider {
public:
	Capabilities Caps() const override {
		return {1, 255, 10, true, 100, true, false, false, "chance_correct"};
	}
	Price DefaultPrice() const override {
		return Price(0.10, 0);
	}
	string DefaultUrl() const override {
		return "https://generativelanguage.googleapis.com/v1beta/decisions";
	}
	string DefaultModel() const override {
		return "gemini-decision-1";
	}
	string PhotosProblem(const vector<Photo> &row, const vector<Photo> &options) const override {
		idx_t total = 0;
		for (auto &photo : row) {
			total += photo.bytes->size();
		}
		return total > MAX_REQUEST_PHOTO_BYTES
		           ? "this row's photos add up to more than 70 MB. Use fewer or smaller photos"
		           : "";
	}
	idx_t PhotoTokens(const Image &image) const override {
		return TOKENS_PER_PHOTO;
	}
	//! Google answers a wrong key with 400, not 401.
	bool KeyRejected(int status, const string &body) const override {
		return status == 401 || status == 403 || (status == 400 && StringUtil::Contains(body, "API_KEY_INVALID"));
	}
	//! A content block or an unreadable photo is about this row, not the setup. Replies seen December 2026.
	bool RowRejected(int status, const string &body) const override {
		if (status == 413) {
			return true;
		}
		JsonDoc parsed(body);
		auto code = GetString(Field(parsed.doc ? parsed.Root() : nullptr, "error"), "code");
		return status == 400 &&
		       (code == "safety" || code == "prohibited_content" || code == "blocklist" || code == "image_safety" ||
		        code == "content_blocked" || StringUtil::Contains(body, "Unable to process input image"));
	}

	HttpCall Build(const Profile &profile, const vector<Item> &items) const override {
		JsonWriter w;
		auto root = yyjson_mut_obj(w.doc);
		yyjson_mut_obj_add(root, w.Str("model"), w.Str(profile.model));
		yyjson_mut_obj_add_val(w.doc, root, "input", InputValue(w, items[0]));
		auto questions = yyjson_mut_obj(w.doc);
		yyjson_mut_obj_add_val(w.doc, questions, "q0", QuestionJson(w, *items[0].question));
		yyjson_mut_obj_add_val(w.doc, root, "questions", questions);

		HttpCall call;
		call.url = profile.url;
		call.headers = {{"Content-Type", "application/json"}, {"x-goog-api-key", profile.api_key}};
		call.body = w.Write(root);
		return call;
	}

	vector<Answer> Parse(const string &body, const vector<Item> &items, Usage &usage) const override {
		JsonDoc parsed(body);
		auto root = parsed.doc ? parsed.Root() : nullptr;
		auto used = Field(root, "usage");
		usage.input_tokens = idx_t(GetNumber(Field(used, "total_input_tokens"), 0));
		usage.output_tokens = idx_t(GetNumber(Field(used, "total_output_tokens"), 0));

		auto &q = *items[0].question;
		Answer answer;
		answer.model = GetString(root, "model", "gemini-decision-1");
		auto blocked = GetString(Field(root, "prompt_feedback"), "block_reason");
		if (!blocked.empty()) {
			answer.error = "refused: Gemini blocked this row (" + blocked + ")";
			return {answer};
		}
		auto a = Field(Field(root, "answers"), "q0");
		if (!a) {
			throw InvalidInputException("typed_ai: Gemini returned no answer: %s", body.substr(0, 300));
		}
		answer.confidence = GetNumber(Field(a, "confidence"));
		if (q.kind == Kind::YES_NO) {
			answer.value = GetNumber(Field(a, "noul"));
		} else if (q.kind == Kind::PICK) {
			answer.choice = GetString(a, "choice");
			auto probs = Field(a, "probabilities");
			for (auto &option : q.options) {
				answer.probabilities.push_back(GetNumber(Field(probs, option.c_str()), 0));
			}
			answer.value = GetNumber(Field(probs, answer.choice.c_str()), 0);
		} else {
			answer.value = GetNumber(Field(a, "score"));
			auto probs = Field(a, "probabilities");
			for (idx_t i = 0; i < q.options.size(); i++) {
				answer.probabilities.push_back(GetNumber(Field(probs, to_string(i).c_str()), 0));
			}
		}
		if (answer.value < 0 || (q.kind == Kind::PICK && answer.choice.empty())) {
			throw InvalidInputException("typed_ai: Gemini sent an answer without a value: %s", body.substr(0, 300));
		}
		return {answer};
	}
};

} // namespace

unique_ptr<Provider> CreateGeminiProvider() {
	return make_uniq<GeminiProvider>();
}

} // namespace typed_ai
} // namespace duckdb
