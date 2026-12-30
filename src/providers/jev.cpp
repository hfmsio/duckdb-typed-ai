// TypeSafe Jev: POST /v1/systemone with one `state` and named typed questions.
// https://docs.typesafe.ai/api
#include "typed_ai/json.hpp"
#include "typed_ai/provider.hpp"

#include <algorithm>

namespace duckdb {
namespace typed_ai {

namespace {

// Jev's limits for one image: https://docs.typesafe.ai/images.md#limits
constexpr idx_t MIN_SIDE = 280;
constexpr idx_t MAX_SIDE = 1568;
constexpr idx_t MB = idx_t(1024) * 1024;
constexpr idx_t MAX_FILE_BYTES = 16 * MB;
// A request is at most 32 MB, and a photo grows by a third when sent as text; leave room for the rest.
constexpr idx_t MAX_REQUEST_PHOTO_BYTES = 23 * MB;
// Tokens Jev takes for a row and one question without the long-context header:
// https://docs.typesafe.ai/models.md#long-context
constexpr idx_t SHORT_CONTEXT = 32000;

//! Jev refuses, never resizes, so the message says how to fix the file.
string JevPhotoProblem(const Photo &photo) {
	auto &image = photo.image;
	auto file_bytes = photo.bytes->size();
	if (image.format != "png" && image.format != "jpg") {
		return StringUtil::Format("this photo is %s; only PNG and JPEG photos work. Convert it first",
		                          StringUtil::Upper(image.format));
	}
	if (image.width == 0 || image.height == 0) {
		return "this photo's size could not be read; the file may be damaged. Save it again as PNG or JPEG";
	}
	if (file_bytes > MAX_FILE_BYTES) {
		return StringUtil::Format("this photo's file is %d MB; the most is 16 MB. Save it smaller first",
		                          file_bytes / MB);
	}
	if (image.width < MIN_SIDE || image.height < MIN_SIDE || image.width > MAX_SIDE || image.height > MAX_SIDE) {
		// The shrink command only helps a photo that is too big.
		auto small = image.width < MIN_SIDE || image.height < MIN_SIDE;
		return StringUtil::Format("this photo is %d x %d pixels; each side must be %d to %d. %s", image.width,
		                          image.height, MIN_SIDE, MAX_SIDE,
		                          small ? "Use a larger original"
		                                : "Resize it first, e.g. magick mogrify -resize '1568x1568>' *.jpg");
	}
	return "";
}

//! A row that is itself JSON (a struct or whole row) goes in as structure, anything else as text. Photos in it
//! appear by ref.
yyjson_mut_val *InputValue(JsonWriter &w, const string &input) {
	if (!input.empty() && (input[0] == '{' || input[0] == '[')) {
		JsonDoc parsed(input);
		if (parsed.doc) {
			return yyjson_val_mut_copy(w.doc, parsed.Root());
		}
	}
	return w.Str(input);
}

//! Lists each photo under its ref in `assets`; Jev swaps every place the ref appears for the picture.
void AddAssets(JsonWriter &w, yyjson_mut_val *assets, const vector<Photo> &photos) {
	for (auto &photo : photos) {
		if (yyjson_mut_obj_get(assets, photo.ref.c_str())) {
			continue;
		}
		auto asset = yyjson_mut_obj(w.doc);
		yyjson_mut_obj_add_str(w.doc, asset, "type", "image");
		yyjson_mut_obj_add(asset, w.Str("format"), w.Str(photo.image.format));
		yyjson_mut_obj_add(asset, w.Str("data_base64"), w.Str(Base64Of(photo)));
		yyjson_mut_obj_add(assets, w.Str(photo.ref), asset);
	}
}

yyjson_mut_val *QuestionJson(JsonWriter &w, const Question &q, yyjson_mut_val *instructions) {
	auto obj = yyjson_mut_obj(w.doc);
	static const char *types[] = {"noul", "choice", "score", "box"};
	yyjson_mut_obj_add_str(w.doc, obj, "type", types[uint8_t(q.kind)]);
	yyjson_mut_obj_add_val(w.doc, obj, "instructions", instructions);

	auto descriptions = w.Raw(q.criteria_json);
	if (q.kind == Kind::YES_NO) {
		if (descriptions) {
			yyjson_mut_obj_add_val(w.doc, obj, "criteria", descriptions);
		}
	} else if (q.kind == Kind::PICK) {
		auto criteria = yyjson_mut_obj(w.doc);
		for (auto &option : q.options) {
			auto description = descriptions ? yyjson_mut_obj_get(descriptions, option.c_str()) : nullptr;
			auto value = description ? yyjson_mut_val_mut_copy(w.doc, description) : yyjson_mut_null(w.doc);
			yyjson_mut_obj_add(criteria, w.Str(option), value);
		}
		yyjson_mut_obj_add_val(w.doc, obj, "criteria", criteria);
	} else if (q.kind == Kind::SCORE) {
		auto levels = yyjson_mut_arr(w.doc);
		for (auto &level : q.options) {
			yyjson_mut_arr_append(levels, w.Str(level));
		}
		yyjson_mut_obj_add_val(w.doc, obj, "criteria", levels);
	}
	return obj;
}

//! Probabilities keyed by option name (choice) or level index (score), in the question's order.
vector<double> ReadProbabilities(yyjson_val *answer, const Question &q) {
	vector<double> result;
	auto probs = Field(answer, "probabilities");
	for (idx_t i = 0; i < q.options.size(); i++) {
		auto key = q.kind == Kind::PICK ? q.options[i] : to_string(i);
		result.push_back(GetNumber(Field(probs, key.c_str()), 0));
	}
	return result;
}

class JevProvider : public Provider {
public:
	Capabilities Caps() const override {
		return {50, 255, 10, true, 300, true, true, true, "spread"};
	}
	string PhotoProblem(const Photo &photo) const override {
		return JevPhotoProblem(photo);
	}
	string PhotosProblem(const vector<Photo> &row, const vector<Photo> &options) const override {
		idx_t total = 0;
		for (auto list : {&row, &options}) {
			for (auto &photo : *list) {
				auto why = JevPhotoProblem(photo);
				if (!why.empty()) {
					return why;
				}
				total += photo.bytes->size();
			}
		}
		if (total > MAX_REQUEST_PHOTO_BYTES) {
			return StringUtil::Format("this row's photos add up to %.1f MB; one request takes at most 23 MB. Use fewer "
			                          "or smaller photos",
			                          double(total) / double(MB));
		}
		return "";
	}
	//! About one input token per 380 pixels (measured October 2026); a little more here, to be safe.
	idx_t PhotoTokens(const Image &image) const override {
		return image.width * image.height / 350 + 1;
	}
	//! Replies seen from Jev, December 2026. Any other 400 (an unknown model, say) is a setup error.
	bool RowRejected(int status, const string &body) const override {
		return status == 413 || (status == 400 && (StringUtil::Contains(body, "max_tokens_exceeded") ||
		                                           StringUtil::Contains(body, "Invalid image request")));
	}
	string Advice(const Profile &profile, const string &body) const override {
		return !profile.long_rows && StringUtil::Contains(body, "max_tokens_exceeded")
		           ? ". The row is too long for Jev: shorten it, or SET typed_long_rows = true"
		           : "";
	}
	Price DefaultPrice() const override {
		return Price(0.042, 0);
	}
	//! The address that stays in the United States costs a tenth more.
	Price PriceAt(const string &host) const override {
		return host == "api.us.typesafe.ai" ? Price(0.0462, 0) : DefaultPrice();
	}
	string DefaultUrl() const override {
		return "https://api.typesafe.ai/v1/systemone";
	}
	string DefaultModel() const override {
		return "jev-latest";
	}

	HttpCall Build(const Profile &profile, const vector<Item> &items) const override {
		JsonWriter w;
		auto root = yyjson_mut_obj(w.doc);
		yyjson_mut_obj_add(root, w.Str("model"), w.Str(profile.model));
		auto questions = yyjson_mut_obj(w.doc);
		auto assets = yyjson_mut_obj(w.doc);

		auto rows = NumberInputs(items);
		bool one_row = *std::max_element(rows.begin(), rows.end()) == 0;
		if (one_row) {
			// One row: the row is the whole state, and its questions are asked plainly.
			yyjson_mut_obj_add_val(w.doc, root, "state", InputValue(w, items[0].Input()));
			for (idx_t i = 0; i < items.size(); i++) {
				yyjson_mut_obj_add(questions, w.Str("q" + to_string(i)),
				                   QuestionJson(w, *items[i].question, w.Str(items[i].question->text)));
			}
		} else {
			// Several rows: each row is a named field of the state, and each question points at its row.
			auto state = yyjson_mut_obj(w.doc);
			idx_t written = 0;
			for (idx_t i = 0; i < items.size(); i++) {
				auto row = "r" + to_string(rows[i]);
				if (rows[i] == written) {
					yyjson_mut_obj_add(state, w.Str(row), InputValue(w, items[i].Input()));
					written++;
				}
				auto instructions = yyjson_mut_obj(w.doc);
				yyjson_mut_obj_add(instructions, w.Str("row"), w.Str("`" + row + "`"));
				yyjson_mut_obj_add(instructions, w.Str("question"), w.Str(items[i].question->text));
				yyjson_mut_obj_add(questions, w.Str("q" + to_string(i)),
				                   QuestionJson(w, *items[i].question, instructions));
			}
			yyjson_mut_obj_add_val(w.doc, root, "state", state);
		}
		yyjson_mut_obj_add_val(w.doc, root, "questions", questions);
		for (auto &item : items) {
			AddAssets(w, assets, item.photos);
			AddAssets(w, assets, item.question->photos);
		}
		bool photos = yyjson_mut_obj_size(assets) > 0;
		if (photos) {
			yyjson_mut_obj_add_val(w.doc, root, "assets", assets);
		}

		HttpCall call;
		call.url = profile.url;
		call.headers = {{"Content-Type", "application/json"}, {"Authorization", "Bearer " + profile.api_key}};
		if (photos) {
			// Jev's photo support is a preview and must be asked for on each request.
			call.headers.emplace_back("TypeSafe-Danger-Zone-Images", "true");
		}
		if (profile.long_rows && one_row && MostTokens(items) > SHORT_CONTEXT) {
			// Only for a single long row: rows that are too long together are split by the caller.
			call.headers.emplace_back("TypeSafe-Danger-Zone-Long-Context", "true");
		}
		call.body = w.Write(root);
		return call;
	}

	//! An upper limit for one row and its questions: a token is at least one byte.
	idx_t MostTokens(const vector<Item> &items) const {
		auto tokens = items[0].Input().size();
		for (auto &photo : items[0].photos) {
			tokens += PhotoTokens(photo.image);
		}
		for (auto &item : items) {
			tokens += item.question->text.size() + item.question->criteria_json.size();
			for (auto &option : item.question->options) {
				tokens += option.size();
			}
			for (auto &photo : item.question->photos) {
				tokens += PhotoTokens(photo.image);
			}
		}
		return tokens;
	}

	vector<Answer> Parse(const string &body, const vector<Item> &items, Usage &usage) const override {
		JsonDoc parsed(body);
		auto root = parsed.doc ? parsed.Root() : nullptr;
		auto answers = Field(root, "answers");
		if (!yyjson_is_obj(answers)) {
			throw InvalidInputException("typed_ai: Jev returned no answers: %s", Clip(body, 300));
		}
		auto model = GetString(root, "model");
		auto used = Field(root, "usage");
		usage.input_tokens = idx_t(GetNumber(Field(used, "input_tokens"), 0));
		usage.output_tokens = idx_t(GetNumber(Field(used, "output_tokens"), 0));

		vector<Answer> result;
		for (idx_t i = 0; i < items.size(); i++) {
			auto &q = *items[i].question;
			auto id = "q" + to_string(i);
			auto a = Field(answers, id.c_str());
			if (!a) {
				throw InvalidInputException("typed_ai: Jev (model %s) left out the answer to %s", model, id);
			}
			Answer answer;
			answer.model = model;
			answer.calibrated = true;
			answer.confidence = GetNumber(Field(a, "confidence"));
			if (q.kind == Kind::YES_NO) {
				answer.value = GetNumber(Field(a, "noul"));
			} else if (q.kind == Kind::BOX) {
				// No value of its own: a box with all four edges counts as the answer.
				auto box = Field(a, "box");
				answer.left = GetNumber(Field(box, "left"));
				answer.top = GetNumber(Field(box, "top"));
				answer.right = GetNumber(Field(box, "right"));
				answer.bottom = GetNumber(Field(box, "bottom"));
				bool whole = answer.left >= 0 && answer.top >= 0 && answer.right >= 0 && answer.bottom >= 0;
				answer.value = whole ? 0 : -1; // confidence stays -1 when Jev gives none
			} else if (q.kind == Kind::PICK) {
				answer.choice = GetString(a, "choice");
				answer.probabilities = ReadProbabilities(a, q);
				answer.value = GetNumber(Field(Field(a, "probabilities"), answer.choice.c_str()), 0);
			} else {
				answer.value = GetNumber(Field(a, "score"));
				answer.probabilities = ReadProbabilities(a, q);
			}
			if (answer.value < 0 || (q.kind == Kind::PICK && answer.choice.empty())) {
				throw InvalidInputException("typed_ai: Jev (model %s) sent an answer without a value for %s", model,
				                            id);
			}
			result.push_back(std::move(answer));
		}
		return result;
	}
};

} // namespace

unique_ptr<Provider> CreateJevProvider() {
	return make_uniq<JevProvider>();
}

} // namespace typed_ai
} // namespace duckdb
