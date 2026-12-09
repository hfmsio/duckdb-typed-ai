// OpenAI Decisions API: POST /v1/decisions with one `input` and a list of typed questions.
// https://developers.openai.com/api/docs/guides/decisions
#include "typed_ai/json.hpp"
#include "typed_ai/provider.hpp"

namespace duckdb {
namespace typed_ai {

namespace {

//! OpenAI states no per-photo count here, so this errs high; real bills then correct the estimate.
constexpr idx_t TOKENS_PER_PHOTO = 1200;

//! Text alone is a string. With photos: one user message holding the row's text and each named photo.
yyjson_mut_val *InputValue(JsonWriter &w, const Item &item) {
	if (item.photos.empty()) {
		return w.Str(item.input);
	}
	auto content = yyjson_mut_arr(w.doc);
	auto add_text = [&](const string &text) {
		auto part = yyjson_mut_obj(w.doc);
		yyjson_mut_obj_add_str(w.doc, part, "type", "input_text");
		yyjson_mut_obj_add(part, w.Str("text"), w.Str(text));
		yyjson_mut_arr_append(content, part);
	};
	bool only_photo = item.photos.size() == 1 && item.input == item.photos[0].ref;
	if (!only_photo) {
		add_text(item.input);
	}
	for (auto &photo : item.photos) {
		if (!only_photo) {
			add_text(photo.ref + ":");
		}
		auto part = yyjson_mut_obj(w.doc);
		yyjson_mut_obj_add_str(w.doc, part, "type", "input_image");
		yyjson_mut_obj_add(part, w.Str("image_url"), w.Str("data:" + MimeTypeOf(photo) + ";base64," + Base64Of(photo)));
		yyjson_mut_arr_append(content, part);
	}
	auto message = yyjson_mut_obj(w.doc);
	yyjson_mut_obj_add_str(w.doc, message, "role", "user");
	yyjson_mut_obj_add_val(w.doc, message, "content", content);
	auto messages = yyjson_mut_arr(w.doc);
	yyjson_mut_arr_append(messages, message);
	return messages;
}

yyjson_mut_val *QuestionJson(JsonWriter &w, const Question &q) {
	auto obj = yyjson_mut_obj(w.doc);
	static const char *types[] = {"predicate", "choice", "score"};
	yyjson_mut_obj_add_str(w.doc, obj, "type", types[uint8_t(q.kind)]);
	yyjson_mut_obj_add_str(w.doc, obj, "name", "q0");

	JsonDoc given(q.criteria_json.empty() ? "{}" : q.criteria_json);
	auto instructions = q.text;
	if (q.kind == Kind::YES_NO) {
		// A predicate has no field for what yes and no mean, so they join the instructions.
		auto yes = GetString(given.Root(), "true");
		auto no = GetString(given.Root(), "false");
		instructions += (yes.empty() ? "" : "\nYes means: " + yes) + (no.empty() ? "" : "\nNo means: " + no);
	}
	yyjson_mut_obj_add(obj, w.Str("instructions"), w.Str(instructions));
	if (q.kind == Kind::YES_NO) {
		return obj;
	}
	auto list = yyjson_mut_arr(w.doc);
	for (auto &option : q.options) {
		auto entry = yyjson_mut_obj(w.doc);
		yyjson_mut_obj_add(entry, w.Str(q.kind == Kind::PICK ? "value" : "label"), w.Str(option));
		auto description = GetString(given.Root(), option.c_str());
		if (!description.empty()) {
			yyjson_mut_obj_add(entry, w.Str("description"), w.Str(description));
		}
		yyjson_mut_arr_append(list, entry);
	}
	yyjson_mut_obj_add_val(w.doc, obj, q.kind == Kind::PICK ? "choices" : "levels", list);
	return obj;
}

class OpenAIDecisionsProvider : public Provider {
public:
	Capabilities Caps() const override {
		return {1, 255, 10, false, 100, true, false, false, "unknown"};
	}
	Price DefaultPrice() const override {
		return Price(0.10, 0);
	}
	string DefaultUrl() const override {
		return "https://api.openai.com/v1/decisions";
	}
	string DefaultModel() const override {
		return "gpt-6-luna";
	}
	string PhotoProblem(const Photo &photo) const override {
		return photo.image.format == "heic" ? "this photo is HEIC; convert it to PNG or JPEG first" : "";
	}
	string PhotosProblem(const vector<Photo> &row, const vector<Photo> &options) const override {
		for (auto &photo : row) {
			auto why = PhotoProblem(photo);
			if (!why.empty()) {
				return why;
			}
		}
		return "";
	}
	idx_t PhotoTokens(const Image &image) const override {
		return TOKENS_PER_PHOTO;
	}
	bool RowRejected(int status, const string &body) const override {
		return status == 413 || (status == 400 && (StringUtil::Contains(body, "context_length_exceeded") ||
		                                           StringUtil::Contains(body, "Invalid image data")));
	}

	HttpCall Build(const Profile &profile, const vector<Item> &items) const override {
		JsonWriter w;
		auto root = yyjson_mut_obj(w.doc);
		yyjson_mut_obj_add(root, w.Str("model"), w.Str(profile.model));
		yyjson_mut_obj_add_val(w.doc, root, "input", InputValue(w, items[0]));
		auto questions = yyjson_mut_arr(w.doc);
		yyjson_mut_arr_append(questions, QuestionJson(w, *items[0].question));
		yyjson_mut_obj_add_val(w.doc, root, "questions", questions);

		HttpCall call;
		call.url = profile.url;
		call.headers = {{"Content-Type", "application/json"}, {"Authorization", "Bearer " + profile.api_key}};
		call.body = w.Write(root);
		return call;
	}

	vector<Answer> Parse(const string &body, const vector<Item> &items, Usage &usage) const override {
		JsonDoc parsed(body);
		auto root = parsed.doc ? parsed.Root() : nullptr;
		auto used = Field(root, "usage");
		usage.input_tokens = idx_t(GetNumber(Field(used, "input_tokens"), 0));
		usage.output_tokens = idx_t(GetNumber(Field(used, "output_tokens"), 0));

		auto &q = *items[0].question;
		Answer answer;
		answer.model = GetString(root, "model");
		auto a = yyjson_arr_get_first(Field(root, "answers"));
		if (!a) {
			throw InvalidInputException("typed_ai: OpenAI returned no answer: %s", body.substr(0, 300));
		}
		if (GetString(a, "type") == "refusal") {
			answer.error = "refused: OpenAI refused to answer this row";
			return {answer};
		}
		answer.confidence = GetNumber(Field(a, "confidence"));
		if (q.kind == Kind::YES_NO) {
			answer.value = GetNumber(Field(a, "probability"));
		} else {
			if (q.kind == Kind::PICK) {
				answer.choice = GetString(a, "choice");
			} else {
				answer.value = GetNumber(Field(a, "score"));
			}
			// Each entry names its option (pick) or level number (score).
			answer.probabilities.assign(q.options.size(), 0);
			size_t idx, max;
			yyjson_val *entry;
			yyjson_arr_foreach(Field(a, "probabilities"), idx, max, entry) {
				for (idx_t i = 0; i < q.options.size(); i++) {
					bool mine = q.kind == Kind::PICK ? GetString(entry, "value") == q.options[i]
					                                 : GetNumber(Field(entry, "value")) == double(i);
					if (mine) {
						answer.probabilities[i] = GetNumber(Field(entry, "probability"), 0);
						if (q.kind == Kind::PICK && q.options[i] == answer.choice) {
							answer.value = answer.probabilities[i];
						}
					}
				}
			}
		}
		if (answer.value < 0 || (q.kind == Kind::PICK && answer.choice.empty())) {
			throw InvalidInputException("typed_ai: OpenAI sent an answer without a value: %s", body.substr(0, 300));
		}
		return {answer};
	}
};

} // namespace

unique_ptr<Provider> CreateOpenAIDecisionsProvider() {
	return make_uniq<OpenAIDecisionsProvider>();
}

} // namespace typed_ai
} // namespace duckdb
