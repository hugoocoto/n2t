#pragma once
#include "cli.hpp"

namespace cli
{
string safe(const string &, size_t cap = string::npos);
bool plugin_id(const string &);
bool reserved(const string &);
void validate_descriptor(const J &, const string &);
string catalog_stamp();
Args split_options(string);
void launch_settings(J &settings, const J &cfg, const string &id);
void app_env(Env &vars, const J &cfg, const string &program);
J launch_arguments(const J &row, const J &plugin, const Args &, Env &);
J versions(bool all);
J discover_apps(string priority, const J &cfg);
J catalog_page(const J &, J rows = {});
J catalog(Call, string id = "");
J application(const J &, const string &);
J local_viewer(string id);
bool desktop_viewer(const J &viewer);
J checked_plugin(string id, string role, Fd &executable, const J &cfg = defaults());
void show_plugins(const J &, string host, bool viewers);
J arguments(const J &descriptor, const Args &, const J &cfg, J *core = nullptr,
            size_t *command = nullptr);
string usage(const J &descriptor);
} // namespace cli
