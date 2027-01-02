#pragma once

#include "esp_http_server.h"

struct WebToken {
	char value[33];
};

esp_err_t web_auth_init();
bool web_auth_active(const WebToken &token);
bool web_auth_session(httpd_req_t *req, WebToken *token = nullptr);
esp_err_t web_auth_status(httpd_req_t *req);
esp_err_t web_auth_login(httpd_req_t *req);
esp_err_t web_auth_password(httpd_req_t *req);
esp_err_t web_auth_logout(httpd_req_t *req);
int web_auth_console(int argc, char **argv);
