#include "web_auth.h"
#include "web.h"

#include <atomic>
#include <climits>
#include <cstdio>
#include <cstring>

#include "bootloader_random.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "mbedtls/private/ctr_drbg.h"
#include "sodium.h"

extern "C" {
#include "pbkdf2-sha256.h"
}

namespace
{
constexpr char kNamespace[] = "uavlink";
constexpr char kPasswordKey[] = "webpass";
constexpr char kDefaultPassword[] = "123456";
constexpr char kCookie[] = "uavlink_session=";
constexpr size_t kPasswordMax = 96;
constexpr int64_t kSessionUs = 8LL * 60 * 60 * 1000000;
constexpr size_t kSessionCount = 8;
constexpr uint32_t kIterations = 120000;
constexpr uint32_t kLegacyIterations = 600000;

struct Credential {
	uint8_t salt[16];
	uint8_t hash[32];
	uint32_t iterations;
};

struct Session {
	WebToken token;
	int64_t until;
};

enum class Operation { Login, Change };
struct Job {
	httpd_req_t *req;
	Operation op;
	WebToken session;
	char body[2 * kPasswordMax + 2];
};

Credential s_credential{};
Session s_sessions[kSessionCount]{};
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
std::atomic<bool> s_ready, s_pending;
int64_t s_next_attempt; // HTTP task only.
Job s_job;
mbedtls_ctr_drbg_context s_rng;
bool s_rng_seeded;

int boot_entropy(void *, unsigned char *out, size_t len)
{
	esp_fill_random(out, len);
	return 0;
}

WebToken token_create()
{
	WebToken value{};
	uint8_t bytes[16]{};
	if (mbedtls_ctr_drbg_random(&s_rng, bytes, sizeof(bytes)) == 0) {
		sodium_bin2hex(value.value, sizeof(value.value), bytes, sizeof(bytes));
	}
	sodium_memzero(bytes, sizeof(bytes));
	return value;
}

bool matches(const Session &session, const WebToken &token, int64_t now)
{
	return session.until > now && sodium_memcmp(session.token.value, token.value, sizeof(token.value)) == 0;
}

WebToken issue_session()
{
	const auto value = token_create();
	if (!value.value[0]) { return value; }
	const auto now = esp_timer_get_time();
	portENTER_CRITICAL(&s_lock);
	Session *slot = &s_sessions[0];
	for (Session &s : s_sessions) {
		if (s.until < slot->until) { slot = &s; }
	}
	*slot = {value, now + kSessionUs};
	portEXIT_CRITICAL(&s_lock);
	return value;
}

void derive(const char *password, const Credential &record, uint8_t (&hash)[32])
{
	escrypt_PBKDF2_SHA256(reinterpret_cast<const uint8_t *>(password), strlen(password),
	                     record.salt, sizeof(record.salt), record.iterations, hash, sizeof(hash));
}

bool valid_password(const char *password)
{
	if (strcmp(password, kDefaultPassword) == 0) { return true; }
	const auto size = strlen(password);
	if (size < 12 || size > kPasswordMax) { return false; }
	for (const auto *p = reinterpret_cast<const unsigned char *>(password); *p; ++p) {
		if (*p < 32 || *p == 127) { return false; }
	}
	return true;
}

bool verify(const char *password)
{
	if (!s_ready) {
		return strlen(password) == sizeof(kDefaultPassword) - 1 &&
		       sodium_memcmp(password, kDefaultPassword, sizeof(kDefaultPassword) - 1) == 0;
	}
	if (!valid_password(password)) { return false; }
	uint8_t hash[32]{};
	derive(password, s_credential, hash);
	const bool ok = sodium_memcmp(hash, s_credential.hash, sizeof(hash)) == 0;
	sodium_memzero(hash, sizeof(hash));
	return ok;
}

bool save_password(const char *password)
{
	Credential next{};
	const bool use_default = strcmp(password, kDefaultPassword) == 0;
	if (!use_default) {
		if (mbedtls_ctr_drbg_random(&s_rng, next.salt, sizeof(next.salt)) != 0) { return false; }
		next.iterations = kIterations;
		derive(password, next, next.hash);
	}
	nvs_handle_t storage;
	if (nvs_open(kNamespace, NVS_READWRITE, &storage) != ESP_OK) { return false; }
	esp_err_t err = use_default ? nvs_erase_key(storage, kPasswordKey) : nvs_set_blob(storage, kPasswordKey, &next, sizeof(next));
	if (use_default && err == ESP_ERR_NVS_NOT_FOUND) { err = ESP_OK; }
	if (err == ESP_OK) { err = nvs_commit(storage); }
	nvs_close(storage);
	if (err != ESP_OK) { return false; }
	s_credential = next;
	portENTER_CRITICAL(&s_lock);
	for (Session &session : s_sessions) { session = {}; }
	portEXIT_CRITICAL(&s_lock);
	s_ready = !use_default;
	return true;
}

esp_err_t response(httpd_req_t *req, const char *status, const char *body)
{
	httpd_resp_set_status(req, status);
	httpd_resp_set_type(req, "text/plain; charset=utf-8");
	httpd_resp_set_hdr(req, "Cache-Control", "no-store");
	return httpd_resp_sendstr(req, body);
}

void signed_in(httpd_req_t *req)
{
	const auto session = issue_session();
	if (!session.value[0]) { response(req, "503 Service Unavailable", "Không tạo được phiên Web."); return; }
	char cookie[120];
	snprintf(cookie, sizeof(cookie), "%s%s; Path=/; HttpOnly; SameSite=Strict", kCookie, session.value);
	httpd_resp_set_hdr(req, "Set-Cookie", cookie);
	response(req, "200 OK", "Đã đăng nhập.");
}

void execute_job()
{
	auto &job = s_job;
	if (job.op == Operation::Login) {
		if (verify(job.body)) { signed_in(job.req); }
		else { response(job.req, "401 Unauthorized", "Mật khẩu không đúng."); }
		return;
	}

	char *next = strchr(job.body, '\n');
	if (!next || !valid_password(next + 1)) {
		response(job.req, "400 Bad Request", "Mật khẩu mới cần 12–96 byte, hoặc nhập 123456 để dùng mặc định.");
		return;
	}
	*next++ = '\0';
	const bool allowed = web_auth_active(job.session) && verify(job.body) && web_auth_active(job.session);
	if (!allowed) {
		response(job.req, "401 Unauthorized", "Mật khẩu hiện tại hoặc phiên đăng nhập không hợp lệ.");
	} else if (save_password(next)) {
		signed_in(job.req);
	} else {
		response(job.req, "500 Internal Server Error", "Không lưu được mật khẩu.");
	}
}

void worker(void *)
{
	execute_job();
	httpd_req_async_handler_complete(s_job.req);
	sodium_memzero(&s_job, sizeof(s_job));
	s_pending = false;
	vTaskDelete(nullptr);
}

esp_err_t submit(httpd_req_t *req, Operation op)
{
	if (!httpd_req_get_hdr_value_len(req, "X-UAVLink")) { return response(req, "403 Forbidden", "Thiếu X-UAVLink."); }
	WebToken token{};
	if (op == Operation::Change && !web_auth_session(req, &token)) {
		return response(req, "401 Unauthorized", "Cần đăng nhập.");
	}
	if (req->content_len == 0 || req->content_len >= sizeof(s_job.body)) {
		return response(req, "400 Bad Request", "Dữ liệu mật khẩu không hợp lệ.");
	}
	char body[sizeof(s_job.body)]{};
	size_t at = 0;
	while (at < req->content_len) {
		const int bytes = httpd_req_recv(req, body + at, req->content_len - at);
		if (bytes <= 0) { sodium_memzero(body, sizeof(body)); return ESP_FAIL; }
		at += bytes;
	}
	if (memchr(body, 0, at)) {
		sodium_memzero(body, sizeof(body));
		return response(req, "400 Bad Request", "Dữ liệu mật khẩu không hợp lệ.");
	}
	const int64_t now = esp_timer_get_time();
	if (now < s_next_attempt || s_pending.exchange(true)) {
		sodium_memzero(body, sizeof(body));
		return response(req, "429 Too Many Requests", "Đợi một lát rồi thử lại.");
	}
	s_next_attempt = now + 1000000;
	if (httpd_req_async_handler_begin(req, &s_job.req) != ESP_OK) {
		sodium_memzero(body, sizeof(body));
		s_pending = false;
		return response(req, "503 Service Unavailable", "Không thể mở phiên xác thực.");
	}
	s_job.op = op;
	s_job.session = token;
	memcpy(s_job.body, body, sizeof(body));
	sodium_memzero(body, sizeof(body));
	// Let the HP0 idle task keep its watchdog cadence during a verifier run.
	if (xTaskCreatePinnedToCore(worker, "web_auth", 6144, nullptr, tskIDLE_PRIORITY, nullptr, 0) != pdPASS) {
		response(s_job.req, "503 Service Unavailable", "Không thể mở phiên xác thực.");
		httpd_req_async_handler_complete(s_job.req);
		sodium_memzero(&s_job, sizeof(s_job));
		s_pending = false;
	}
	return ESP_OK;
}
} // namespace

esp_err_t web_auth_seed(void)
{
	static constexpr unsigned char label[] = "UAVLink Web";
	mbedtls_ctr_drbg_init(&s_rng);
	bootloader_random_enable();
	const int rc = mbedtls_ctr_drbg_seed(&s_rng, boot_entropy, nullptr, label, sizeof(label) - 1);
	bootloader_random_disable();
	if (rc != 0) { return ESP_FAIL; }
	// Keep the boot seed across the lifetime of this firmware session.
	mbedtls_ctr_drbg_set_reseed_interval(&s_rng, INT_MAX);
	s_rng_seeded = true;
	return ESP_OK;
}

esp_err_t web_auth_init()
{
	if (!s_rng_seeded) { return ESP_ERR_INVALID_STATE; }
	nvs_handle_t storage;
	const auto err = nvs_open(kNamespace, NVS_READONLY, &storage);
	if (err == ESP_ERR_NVS_NOT_FOUND) { return ESP_OK; }
	if (err != ESP_OK) { return err; }
	size_t size = sizeof(s_credential);
	const auto loaded = nvs_get_blob(storage, kPasswordKey, &s_credential, &size);
	nvs_close(storage);
	if (loaded == ESP_ERR_NVS_NOT_FOUND) { return ESP_OK; }
	if (loaded != ESP_OK) { return loaded; }
	if (size == offsetof(Credential, iterations)) { s_credential.iterations = kLegacyIterations; }
	else if (size != sizeof(s_credential) || s_credential.iterations != kIterations) { return ESP_ERR_INVALID_SIZE; }
	s_ready = true;
	return ESP_OK;
}

bool web_auth_active(const WebToken &token)
{
	if (!token.value[0]) { return false; }
	const auto now = esp_timer_get_time();
	bool ok = false;
	portENTER_CRITICAL(&s_lock);
	for (const auto &s : s_sessions) { ok |= matches(s, token, now); }
	portEXIT_CRITICAL(&s_lock);
	return ok;
}

bool web_auth_session(httpd_req_t *req, WebToken *token)
{
	char cookies[512];
	if (httpd_req_get_hdr_value_str(req, "Cookie", cookies, sizeof(cookies)) != ESP_OK) { return false; }
	char *save = nullptr;
	for (char *part = strtok_r(cookies, ";", &save); part; part = strtok_r(nullptr, ";", &save)) {
		while (*part == ' ' || *part == '\t') { ++part; }
		constexpr size_t prefix = sizeof(kCookie) - 1;
		if (strncmp(part, kCookie, prefix) != 0) { continue; }
		WebToken value{};
		if (strlen(part + prefix) != sizeof(value.value) - 1) { return false; }
		memcpy(value.value, part + prefix, sizeof(value.value));
		if (!web_auth_active(value)) { return false; }
		if (token) { *token = value; }
		return true;
	}
	return false;
}

esp_err_t web_auth_status(httpd_req_t *req)
{
	char json[80];
	snprintf(json, sizeof(json), "{\"configured\":%s,\"authenticated\":%s}",
	         s_ready ? "true" : "false", web_auth_session(req) ? "true" : "false");
	httpd_resp_set_type(req, "application/json");
	httpd_resp_set_hdr(req, "Cache-Control", "no-store");
	return httpd_resp_sendstr(req, json);
}

esp_err_t web_auth_login(httpd_req_t *req) { return submit(req, Operation::Login); }
esp_err_t web_auth_password(httpd_req_t *req) { return submit(req, Operation::Change); }

esp_err_t web_auth_logout(httpd_req_t *req)
{
	if (!httpd_req_get_hdr_value_len(req, "X-UAVLink")) { return response(req, "403 Forbidden", "Thiếu X-UAVLink."); }
	WebToken token{};
	if (web_auth_session(req, &token)) {
		const auto now = esp_timer_get_time();
		portENTER_CRITICAL(&s_lock);
		for (auto &s : s_sessions) { if (matches(s, token, now)) { s = {}; } }
		portEXIT_CRITICAL(&s_lock);
	}
	httpd_resp_set_hdr(req, "Set-Cookie", "uavlink_session=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
	return response(req, "200 OK", "Đã đăng xuất.");
}

int web_auth_console(int argc, char **argv)
{
	if (argc != 2 || strcmp(argv[1], "reset") != 0) {
		printf("webpass reset - ve mat khau mac dinh, dong tat ca phien Web\n");
		return 1;
	}
	if (s_pending.exchange(true)) {
		printf("Dang xac thuc, thu lai sau\n");
		return 1;
	}
	const bool ok = save_password(kDefaultPassword);
	s_pending = false;
	printf("%s\n", ok ? "Da dat lai mat khau Web" : "Khong luu duoc mat khau Web");
	return ok ? 0 : 1;
}
