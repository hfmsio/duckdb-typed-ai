#pragma once

#include "typed_ai/types.hpp"

namespace duckdb {
namespace typed_ai {

//! The seam every provider sits behind. A provider only builds request text and reads response text;
//! it never touches the network, so it can be tested with saved JSON.
class Provider {
public:
	virtual ~Provider() = default;

	virtual Capabilities Caps() const = 0;
	//! Price.Known() is false when the provider has no public price table.
	virtual Price DefaultPrice() const = 0;
	//! The price at this host, where a provider charges more for one of its addresses.
	virtual Price PriceAt(const string &host) const {
		return DefaultPrice();
	}
	virtual string DefaultUrl() const = 0;
	//! Empty when the profile must name a model.
	virtual string DefaultModel() const = 0;

	virtual HttpCall Build(const Profile &profile, const vector<Item> &items) const = 0;
	//! One answer per item, in order. Throws InvalidInputException when the body is not a valid answer.
	virtual vector<Answer> Parse(const string &body, const vector<Item> &items, Usage &usage) const = 0;

	//! Why this provider will not take this photo, or empty. Only asked of providers that take photos.
	virtual string PhotoProblem(const Photo &photo) const {
		return "";
	}
	//! Why one row's photos (its own and its options') cannot go in one request, or empty.
	virtual string PhotosProblem(const vector<Photo> &row, const vector<Photo> &options) const {
		return "";
	}
	//! Estimated input tokens one photo costs.
	virtual idx_t PhotoTokens(const Image &image) const {
		return 0;
	}
	//! True when a refused request is the fault of the rows in it (too big, bad photo), not of the setup.
	virtual bool RowRejected(int status, const string &body) const {
		return false;
	}

	//! What the user can do about a refused row, or empty. Added to the reason.
	virtual string Advice(const Profile &profile, const string &body) const {
		return "";
	}

	//! True when this reply means the key itself is wrong.
	virtual bool KeyRejected(int status, const string &body) const {
		return status == 401 || status == 403;
	}

	//! Every provider name, in the order they are listed to users.
	static const vector<string> &Names();
	//! Throws for a name not in Names().
	static unique_ptr<Provider> Create(const string &name);
};

unique_ptr<Provider> CreateJevProvider();
unique_ptr<Provider> CreateOpenAIProvider();
unique_ptr<Provider> CreateOpenAIDecisionsProvider();
unique_ptr<Provider> CreateGeminiProvider();

} // namespace typed_ai
} // namespace duckdb
