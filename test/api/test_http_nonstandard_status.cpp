#include "catch.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception/http_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/http/http_util.hpp"

using namespace duckdb;

namespace {

//! One scripted request: every send answers with the given raw status, counting the sends.
struct ScriptedServer {
	explicit ScriptedServer(int32_t raw_status, string redirected_url = string())
	    : raw_status(raw_status), redirected_url(std::move(redirected_url)) {
	}

	unique_ptr<HTTPResponse> Respond() {
		sends++;
		auto response = make_uniq<HTTPResponse>(raw_status);
		response->reason = HTTPUtil::GetStatusMessage(response->status);
		if (!redirected_url.empty()) {
			response->url = redirected_url;
		}
		return response;
	}

	int32_t raw_status;
	string redirected_url;
	idx_t sends = 0;
};

} // namespace

TEST_CASE("Non-standard status codes map to INVALID but keep their raw value", "[http]") {
	// Out-of-range codes collapse to INVALID in the enum
	REQUIRE(HTTPUtil::ToStatusCode(618) == HTTPStatusCode::INVALID);
	REQUIRE(HTTPUtil::ToStatusCode(999) == HTTPStatusCode::INVALID);
	REQUIRE(HTTPUtil::ToStatusCode(0) == HTTPStatusCode::INVALID);
	REQUIRE(HTTPUtil::ToStatusCode(42) == HTTPStatusCode::INVALID);
	// In-range codes keep their value, assigned or not
	REQUIRE(HTTPUtil::ToStatusCode(199) == static_cast<HTTPStatusCode>(199));
	REQUIRE(HTTPUtil::ToStatusCode(200) == HTTPStatusCode::OK_200);
	REQUIRE(HTTPUtil::ToStatusCode(599) == static_cast<HTTPStatusCode>(599));

	// A response built from the integer status line preserves it
	HTTPResponse non_standard(618);
	REQUIRE(non_standard.status == HTTPStatusCode::INVALID);
	REQUIRE(non_standard.raw_status == 618);
	// A response built from a known enum value mirrors it into the raw status
	HTTPResponse not_found(HTTPStatusCode::NotFound_404);
	REQUIRE(not_found.raw_status == 404);
	HTTPResponse no_response(HTTPStatusCode::INVALID);
	REQUIRE(no_response.raw_status == 0);

	// The error-message rendering of each case
	REQUIRE(HTTPUtil::StatusDescription(non_standard) == "HTTP 618 (non-standard)");
	REQUIRE(HTTPUtil::StatusDescription(not_found) == "HTTP 404");
	REQUIRE(HTTPUtil::StatusDescription(no_response) == "no HTTP response");
	REQUIRE(HTTPUtil::StatusDescription(HTTPResponse(199)) == "HTTP 199");
}

TEST_CASE("Non-standard status codes >= 500 are retried like server errors", "[http]") {
	// The one place that classifies them: a received response's own retry eligibility
	REQUIRE(HTTPResponse(618).ShouldRetry());
	REQUIRE(HTTPResponse(999).ShouldRetry());
	REQUIRE(HTTPResponse(500).ShouldRetry());
	// Codes below 500 describe the request, like a 4xx: final
	REQUIRE_FALSE(HTTPResponse(199).ShouldRetry());
	REQUIRE_FALSE(HTTPResponse(42).ShouldRetry());
	REQUIRE_FALSE(HTTPResponse(404).ShouldRetry());
	// No status line at all stays a transport failure, judged by the request error
	REQUIRE_FALSE(HTTPResponse(0).ShouldRetry());

	HTTPUtil http_util;
	HTTPParams params(http_util);
	params.retries = 2;
	params.retry_wait_ms = 0;
	HTTPHeaders headers;

	struct RequestOutcome {
		idx_t sends = 0;
		string error_message;
		unique_ptr<HTTPResponse> response;
	};
	auto run_request = [&](int32_t raw_status) {
		GetRequestInfo request("http://releases.example.com/v1.0/file.parquet", headers, params, nullptr, nullptr);
		ScriptedServer server(raw_status);
		RequestOutcome outcome;
		try {
			outcome.response = HTTPUtil::RunRequestWithRetry([&]() { return server.Respond(); }, request, {});
		} catch (const std::exception &e) {
			outcome.error_message = e.what();
		}
		outcome.sends = server.sends;
		return outcome;
	};

	// A 618 consumes every configured retry, then the error names the real code
	auto non_standard = run_request(618);
	REQUIRE(non_standard.sends == 3);
	REQUIRE(StringUtil::Contains(non_standard.error_message, "HTTP 618 (non-standard)"));
	REQUIRE(StringUtil::Contains(non_standard.error_message, "http://releases.example.com/v1.0/file.parquet"));

	// So does a 999
	auto triple_nine = run_request(999);
	REQUIRE(triple_nine.sends == 3);
	REQUIRE(StringUtil::Contains(triple_nine.error_message, "HTTP 999 (non-standard)"));

	// A 199 is in the enum's range and final: one send, and the failed response is handed back to the caller
	auto informational = run_request(199);
	REQUIRE(informational.sends == 1);
	REQUIRE(informational.response);
	REQUIRE_FALSE(informational.response->Success());
	REQUIRE(informational.response->raw_status == 199);

	// A response without any status line and without a request error is final as well, with its raw status kept at 0
	auto no_response = run_request(0);
	REQUIRE(no_response.sends == 1);
	REQUIRE(no_response.response);
	REQUIRE_FALSE(no_response.response->Success());
	REQUIRE(HTTPUtil::StatusDescription(*no_response.response) == "no HTTP response");
}

TEST_CASE("A thrown non-standard status is judged like a received one", "[http]") {
	HTTPUtil http_util;
	HTTPParams params(http_util);
	params.retries = 2;
	params.retry_wait_ms = 0;
	HTTPHeaders headers;
	const string url = "http://releases.example.com/v1.0/file.parquet";

	// A response handler turns the 618 into an exception before the retry loop sees the response,
	// as the httpfs handlers do; the raw status must survive the exception round-trip
	GetRequestInfo request(url, headers, params, nullptr, nullptr);
	idx_t sends = 0;
	string error_message;
	try {
		HTTPUtil::RunRequestWithRetry(
		    [&]() -> unique_ptr<HTTPResponse> {
			    sends++;
			    HTTPResponse response(618);
			    throw HTTPException(response.raw_status, response.body, response.headers, response.reason,
			                        "HTTP GET error on '%s' (HTTP 618 (non-standard))", url);
		    },
		    request, {});
	} catch (const std::exception &e) {
		error_message = e.what();
	}
	REQUIRE(sends == 3);
	REQUIRE(StringUtil::Contains(error_message, "HTTP 618 (non-standard)"));

	// The raw status also parses back out of the serialized exception
	HTTPResponse thrown(618);
	HTTPException error(thrown.raw_status, thrown.body, thrown.headers, thrown.reason, "HTTP GET error");
	ErrorData error_data(error);
	REQUIRE(error_data.ExtraInfo().at("status_code") == "618");
}

TEST_CASE("The error message names the final URL when redirects moved the request", "[http]") {
	HTTPUtil http_util;
	HTTPParams params(http_util);
	params.retries = 0;
	params.retry_wait_ms = 0;
	HTTPHeaders headers;
	const string requested = "https://github.com/duckdb/duckdb-data/releases/download/v1.0/file.parquet";
	const string redirected = "https://release-assets.githubusercontent.com/file.parquet";

	auto run_request = [&](const string &final_url) {
		GetRequestInfo request(requested, headers, params, nullptr, nullptr);
		ScriptedServer server(618, final_url);
		string error_message;
		try {
			HTTPUtil::RunRequestWithRetry([&]() { return server.Respond(); }, request, {});
		} catch (const std::exception &e) {
			error_message = e.what();
		}
		return error_message;
	};

	// The client recorded a final URL that differs from the requested one
	auto moved = run_request(redirected);
	REQUIRE(StringUtil::Contains(moved, requested));
	REQUIRE(StringUtil::Contains(moved, "(redirected to '" + redirected + "')"));

	// Without redirects the message carries the requested URL only
	auto direct = run_request(string());
	REQUIRE(StringUtil::Contains(direct, requested));
	REQUIRE_FALSE(StringUtil::Contains(direct, "redirected to"));
	// A client that reports the requested URL back is not a redirect either
	auto same = run_request(requested);
	REQUIRE_FALSE(StringUtil::Contains(same, "redirected to"));
}
