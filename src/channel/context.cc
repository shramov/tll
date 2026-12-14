/*
 * Copyright (c) 2018-2021 Pavel Shramov <shramov@mexmat.net>
 *
 * tll is free software; you can redistribute it and/or modify
 * it under the terms of the MIT license. See LICENSE for details.
 */

#include "build-config.h"

#include <map>
#include <memory>
#include <set>
#include <shared_mutex>
#include <string>
#include <variant>

#include <dlfcn.h>

#include "tll/channel.h"
#include "tll/channel/impl.h"
#include "tll/channel/module.h"
#include "tll/config.h"
#include "tll/logger.h"
#include "tll/logger/prefix.h"
#include "tll/keyring.h"
#include "tll/stat.h"
#include "tll/util/listiter.h"
#include "tll/util/refptr.h"
#include "tll/util/value_tree_check.h"

#include "stat-internal.h"
#include "channel/channels.h"

#include "channel/async.h"
#include "channel/blocks.h"
#include "channel/convert.h"
#include "channel/direct.h"
#include "channel/ipc.h"
#include "channel/file-init.h"
#include "channel/filter.h"
#include "channel/framed.h"
#ifdef WITH_RAPIDJSON
#include "channel/json.h"
#endif
#include "channel/loader.h"
#include "channel/lz4.h"
#include "channel/lz4block.h"
#include "channel/mem.h"
#include "channel/null.h"
#include "channel/pub.h"
#include "channel/pub-mem.h"
#include "channel/random.h"
#include "channel/rate.h"
#include "channel/resolve.h"
#include "channel/rotate.h"
#include "channel/serial.h"
#include "channel/seq-check.h"
#include "channel/stream-server.h"
#include "channel/tcp.h"
#include "channel/timeit.h"
#include "channel/timeline.h"
#include "channel/timer.h"
#include "channel/udp.h"
#include "channel/yaml.h"
#include "channel/zero.h"

using namespace tll;

TLL_DEFINE_IMPL(ChLoader);
TLL_DEFINE_IMPL(ChNull);
TLL_DEFINE_IMPL(tll::channel::Convert);
TLL_DEFINE_IMPL(tll::channel::Filter);
TLL_DEFINE_IMPL(tll::channel::Random);
TLL_DEFINE_IMPL(tll::channel::SeqCheck);

TLL_DECLARE_IMPL(tll::channel::Async);
TLL_DECLARE_IMPL(tll::channel::Blocks);
TLL_DECLARE_IMPL(ChDirect);
TLL_DECLARE_IMPL(ChIpc);
TLL_DECLARE_IMPL(channel::FileInit);
TLL_DECLARE_IMPL(Framed);
#ifdef WITH_RAPIDJSON
TLL_DECLARE_IMPL(ChJSON);
#endif
TLL_DECLARE_IMPL(ChMem);
TLL_DECLARE_IMPL(ChLZ4);
TLL_DECLARE_IMPL(ChLZ4B);
TLL_DECLARE_IMPL(ChPubMem);
TLL_DECLARE_IMPL(ChPubServer);
TLL_DECLARE_IMPL(ChSerial);
TLL_DECLARE_IMPL(tll::channel::StreamServer);
TLL_DECLARE_IMPL(tll::channel::Rate);
TLL_DECLARE_IMPL(tll::channel::Resolve);
TLL_DECLARE_IMPL(tll::channel::Rotate);
TLL_DECLARE_IMPL(ChTcp);
TLL_DECLARE_IMPL(ChTimer);
TLL_DECLARE_IMPL(ChTimeIt);
TLL_DECLARE_IMPL(tll::channel::TimeLine);
TLL_DECLARE_IMPL(ChUdp);
TLL_DECLARE_IMPL(ChYaml);
TLL_DECLARE_IMPL(ChZero);

struct tll_channel_context_t : public tll::util::refbase_t<tll_channel_context_t>
{
	Logger _log = {"tll.context"};
	tll::stat::OwnedList stat_list;

	static constexpr auto parent_keyring = tll::keyring::Process;
	std::atomic<int> _keyring = {0};

	using impl_t = std::variant<const tll_channel_impl_t *, tll::Channel::Url>;
	std::map<std::string, impl_t, std::less<>> registry;
	std::map<std::string_view, tll_channel_t *> channels;
	std::map<std::string, scheme::SchemePtr, std::less<>> scheme_cache;
	std::map<void *, tll_channel_module_t *> modules;
	std::shared_mutex scheme_cache_lock;
	mutable std::shared_mutex channel_lock;

	auto rlock() const { return std::shared_lock<std::shared_mutex>(channel_lock); }
	auto wlock() const { return std::unique_lock<std::shared_mutex>(channel_lock); }

	std::atomic<unsigned> _noname_idx = 0;

	Config config;
	Config config_defaults;

	tll_channel_context_t(Config defaults) : config_defaults(defaults)
	{
		_log.debug("Initialize new context");
		reg(&tll::channel::Async::impl);
		reg(&tll::channel::Blocks::impl);
		reg(&tll::channel::Convert::impl);
		reg(&ChDirect::impl);
		reg(&ChIpc::impl);
		reg(&channel::FileInit::impl);
		reg(&channel::Filter::impl);
		reg(&Framed::impl);
#ifdef WITH_RAPIDJSON
		reg(&ChJSON::impl);
#endif
		reg(&ChMem::impl);
		reg(&ChLZ4::impl);
		reg(&ChLZ4B::impl);
		reg(&ChLoader::impl);
		reg(&ChNull::impl);
		reg(&ChPubMem::impl);
		reg(&ChPubServer::impl);
		reg(&tll::channel::Random::impl);
		reg(&tll::channel::Rate::impl);
		reg(&tll::channel::Resolve::impl);
		reg(&tll::channel::Rotate::impl);
		reg(&ChSerial::impl);
		reg(&tll::channel::StreamServer::impl);
		reg(&ChTcp::impl);
		reg(&ChTimeIt::impl);
		reg(&tll::channel::TimeLine::impl);
		reg(&ChTimer::impl);
		reg(&ChUdp::impl);
		reg(&ChYaml::impl);
		reg(&ChZero::impl);

		reg(&tll::channel::SeqCheck::impl);

		auto cfg = tll::Channel::Url::parse("udp://;udp.multicast=yes");
		if (cfg) alias_reg("mudp", *cfg, tll::Logger::Trace);
	}

	~tll_channel_context_t()
	{
		_log.info("Destroy context");
		for (auto & m : modules) {
			if (m.second->free)
				(*m.second->free)(m.second, this);
			dlclose(m.first);
		}
		modules.clear();
		channels.clear();
		if (_keyring) {
			if (auto r = tll_keyring_unlink(_keyring, parent_keyring); r)
				_log.warning("Failed to unlink context keyring: {}", strerror(-r));
		}
		_keyring = 0;
	}

	tll_channel_t * init(std::string_view params, tll_channel_t *master, const tll_channel_impl_t *impl)
	{
		auto url = ConfigUrl::parse(params);
		if (!url)
			return _log.fail(nullptr, "Invalid url '{}': {}", params, url.error());
		return init(*url, master, impl);
	}

	tll_channel_t * init(const Channel::Url &url, tll_channel_t *master, const tll_channel_impl_t *impl);

	tll_channel_t * get(std::string_view name) const
	{
		auto lock = rlock();
		auto it = channels.find(name);
		if (it == channels.end()) return nullptr;
		return it->second;
	}

	int reg(const tll_channel_impl_t *impl, std::string_view name = "", tll::Logger::level_t level = tll::Logger::Trace)
	{
		if (name.empty())
			name = impl->name;
		if (name != impl->name)
			_log.log(level, "Register channel {} as {}", impl->name, name);
		else
			_log.log(level, "Register channel {}", impl->name);
		auto lock = wlock();
		if (!registry.emplace(name, impl).second)
			return _log.fail(EEXIST, "Failed to register '{}': duplicate name", name);
		return 0;
	}

	int unreg(const tll_channel_impl_t *impl, std::string_view name = "")
	{
		if (name.empty())
			name = impl->name;
		auto lock = wlock();
		auto it = registry.find(name);
		if (it == registry.end())
			return _log.fail(ENOENT, "Failed to unregister '{}': not found", name);
		if (!std::holds_alternative<const tll_channel_impl_t *>(it->second))
			return _log.fail(EINVAL, "Failed to unregister '{}': not impl, but alias", name);
		if (std::get<const tll_channel_impl_t *>(it->second) != impl)
			return _log.fail(EINVAL, "Failed to unregister '{}': invalid impl pointer", name);
		registry.erase(it);
		return 0;
	}

	int alias_reg(std::string_view name, tll::Channel::Url cfg, tll::Logger::level_t level = tll::Logger::Debug)
	{
		if (name.empty())
			return _log.fail(EINVAL, "Failed to register: Empty alias name");
		constexpr std::string_view keys[] = {"tll.host", "name"};

		for (auto &k : keys) {
			auto v = cfg.get(k);
			if (!v || v->empty()) continue;
			return _log.fail(EINVAL, "Aliases has non-empty field '{}'", *v);
		}

		tll::Channel::Url url = cfg.copy();
		auto lock = wlock();
		if (auto r = lookup(cfg); !r)
			return _log.fail(ENOENT, "Failed to register '{}': can not resolve protocol '{}': {}", name, cfg.proto(), r.error());
		_log.log(level, "Register alias {} as {}", name, cfg.proto());
		if (!registry.emplace(name, cfg).second)
			return _log.fail(EEXIST, "Failed to register '{}': duplicate name", name);
		return 0;
	}

	int alias_unreg(std::string_view name, tll::Channel::Url cfg)
	{
		if (name.empty())
			return _log.fail(EINVAL, "Failed to unregister: Empty alias name");
		auto lock = wlock();
		auto it = registry.find(name);
		if (it == registry.end())
			return _log.fail(ENOENT, "Failed to unregister '{}': not found", name);
		if (!std::holds_alternative<tll::Channel::Url>(it->second))
			return _log.fail(EINVAL, "Failed to unregister '{}': not alias, but impl", name);
		if (std::get<tll::Channel::Url>(it->second).proto() != cfg.proto())
			return _log.fail(EINVAL, "Failed to unregister '{}': invalid alias protocol", name, cfg.proto());
		registry.erase(it);
		return 0;
	}

	static constexpr std::string_view library_suffix()
	{
#ifdef __APPLE__
		return "dylib";
#else
		return "so";
#endif
	}

	int load(std::string_view p, std::string_view symbol, const tll::ConstConfig &cfg)
	{
		std::string_view name = p;
		auto sep = name.rfind('/');
		if (sep != name.npos)
			name = name.substr(sep + 1);
		auto log = _log.prefix("Module {}:", name);

		auto path = fmt::format("{}lib{}.{}", sep == name.npos?std::string():p.substr(0, sep + 1), name, library_suffix());

		log.info("Loading from {}", path);
		std::unique_ptr<void, void (*)(void *)> module = {
			dlopen(path.c_str(), RTLD_LOCAL | RTLD_NOW),
			[](void *m) { if (m) dlclose(m); }
		};

		if (!module)
			return log.fail(EINVAL, "Failed to load: {}", dlerror());

		auto it = modules.find(module.get());
		if (it != modules.end()) {
			log.info("Module already loaded");
			return 0;
		}

		if (!symbol.size())
			symbol = "tll_channel_module";

		auto func = (tll_channel_module_func_t) dlsym(module.get(), symbol.data());

		// XXX: Temporary code, remove when transition is finished
		if (!func && symbol == "channel_module") {
			func = (tll_channel_module_func_t) dlsym(module.get(), "tll_channel_module");
		} else if (!func && symbol == "tll_channel_module") {
			func = (tll_channel_module_func_t) dlsym(module.get(), "channel_module");
		}

		if (!func)
			return log.fail(EINVAL, "Failed to load: {} not found", symbol);

		auto f = func();
		if (!f)
			return log.fail(EINVAL, "Module loader {} returns null pointer", symbol);

		if (f->version > TLL_CHANNEL_MODULE_VERSION)
			return log.fail(EINVAL, "Mismatched module version: expected {}, got {}", TLL_CHANNEL_MODULE_VERSION, f->version);

		if (f->flags & TLL_CHANNEL_MODULE_DLOPEN_GLOBAL)
			log.warning("TLL_CHANNEL_MODULE_DLOPEN_GLOBAL flag is deprecated and ignored");

		if (f->init) {
			auto r = 0;
			if (f->version == 1) {
				r = (*(tll_channel_module_init_v1_t *) f->init)(f, this);
			} else
				r = (*f->init)(f, this, cfg);
			if (r)
				return log.fail(EINVAL, "Failed to load: init function returned error");
		}

		if (f->impl) {
			for (auto i = f->impl; *i; i++) {
				reg(*i, "", Logger::Info);
			}
		} else if (!f->init)
			log.info("No channels defined in module {}:{}", path, symbol);
		modules.insert({module.release(), f});
		return 0;
	}

	const impl_t * lookup(std::string_view proto) const
	{
		_log.trace("Lookup proto '{}'", proto);
		auto i = registry.find(proto);
		if (i != registry.end())
			return &i->second;

		auto sep = proto.find('+');
		if (sep == proto.npos)
			return nullptr;

		auto prefix = proto.substr(0, sep + 1);

		_log.trace("Lookup prefix '{}'", prefix);
		i = registry.find(prefix);
		if (i == registry.end())
			return nullptr;

		return &i->second;
	}

	tll::result_t<const tll_channel_impl_t *> lookup(tll::Channel::Url &url) const
	{
		auto proto = url.proto();
		do {
			if (proto.empty())
				return error("Missing or empty protocol");
			auto impl = lookup(proto);
			if (!impl)
				return error(fmt::format("Channel impl '{}' not found", proto));
			if (std::holds_alternative<const tll_channel_impl_t *>(*impl))
				return std::get<const tll_channel_impl_t *>(*impl);
			auto alias = std::get<tll::Channel::Url>(*impl);
			_log.debug("Found alias '{}' for '{}'", alias.proto(), proto);
			auto aproto = alias.proto();
			auto sep = proto.find('+');
			if (sep != proto.npos && aproto.back() == '+') {
				proto = aproto + proto.substr(sep + 1);
			} else
				proto = aproto;
			for (auto &[k, v]: alias.browse("**")) {
				if (k == "tll.proto" || k == "tll.host") continue;
				if (url.has(k))
					return error(fmt::format("Duplicate field '{}': both in alias '{}' and in url", k, alias.proto()));
				url.set(k, *v.get());
			}
			url.proto(proto);
		} while (true);
		return nullptr;
	}

	const tll_scheme_t * scheme_load(std::string_view url, bool cache)
	{
		if (url.substr(0, 10) == "channel://") {
			auto name = url.substr(10);
			std::string_view tag = "data";
			if (auto sep = name.find_last_of(":"); sep != name.npos) {
				tag = name.substr(sep + 1);
				name = name.substr(0, sep);
			}
			auto c = static_cast<tll::Channel *>(get(name));
			if (!c)
				return _log.fail(nullptr, "Failed to load scheme '{}', channel '{}' not found", url, name);
			int id = TLL_MESSAGE_DATA;
			if (tag == "data" || tag == "")
				id = TLL_MESSAGE_DATA;
			else if (tag == "control")
				id = TLL_MESSAGE_CONTROL;
			else if (tag == "state")
				id = TLL_MESSAGE_STATE;
			else if (tag == "channel")
				id = TLL_MESSAGE_CHANNEL;
			else {
				auto v = c->config().getT<int>(fmt::format("scheme-tag-map.{}", tag));
				if (!v)
					return _log.fail(nullptr, "Failed to load scheme, channel '{}' has invalid export tag '{}': {}", url, name, tag, v.error());
				id = *v;
			}
			return tll_scheme_ref(tll_channel_scheme(c, id));
		}

		auto hashproto = (url.substr(0, 6 + 3) == "sha256://");

		if (!cache && !hashproto)
			return Scheme::load(url);

		{
			std::shared_lock<std::shared_mutex> lock(scheme_cache_lock);
			auto it = scheme_cache.find(url);
			if (it != scheme_cache.end())
				return it->second->ref();
		}

		if (hashproto)
			return _log.fail(nullptr, "Hashed scheme '{}' not found in the cache", url);

		auto result = Scheme::load(url);
		if (!result) return nullptr;

		{
			std::unique_lock<std::shared_mutex> lock(scheme_cache_lock);
			if (!scheme_cache.insert({std::string(url), scheme::SchemePtr {result->ref()}}).second)
				return result;
			auto hash = result->dump("sha256");
			if (hash) {
				_log.debug("Register scheme hash '{}'", *hash);
				scheme_cache.insert({std::string(*hash), scheme::SchemePtr {result->ref()}});
			}
		}
		return result;
	}

	int keyring() const
	{
		if (auto r = _keyring.load(std::memory_order_acquire); r)
			return r;

		auto lock = wlock(); // Single use of the lock, not important which one
		if (_keyring)
			return _keyring;

		auto krname = fmt::format("tll:context:{:x}", (intptr_t) this);
		if (auto r = tll_keyring_new(krname.c_str(), parent_keyring); r > 0)
			const_cast<tll_channel_context_t *>(this)->_keyring = r;
		else
			_log.error("Failed to create context keyring: {}", strerror(-r));

		return _keyring;
	}
};

std::mutex _context_lock;
tll::util::refptr_t<tll_channel_context_t> _context;

namespace {
void context_init()
{
	if (!_context) {
		std::unique_lock lock(_context_lock);
		if (_context) return;
		_context.reset(new tll_channel_context_t(Config()));
	}
}

tll_channel_context_t * context(tll_channel_context_t *ctx = nullptr)
{
	if (ctx)
		return ctx;
	context_init();
	return _context.get();
}
}

tll_channel_context_t * tll_channel_context_new(tll_config_t *defaults)
{
	Config cfg;
	if (defaults)
		cfg = Config(defaults);
	return new tll_channel_context_t(cfg);
}

tll_channel_context_t * tll_channel_context_ref(tll_channel_context_t * ctx)
{
	if (!ctx) return nullptr;
	return ctx->ref();
}

void tll_channel_context_free(tll_channel_context_t * ctx)
{
	if (!ctx) return;
	ctx->unref();
}

tll_channel_context_t * tll_channel_context_default()
{
	return context();
}

tll_config_t * tll_channel_context_config(tll_channel_context_t *c)
{
	if (!c) return 0;
	tll_config_ref(c->config);
	return c->config;
}

tll_config_t * tll_channel_context_config_defaults(tll_channel_context_t *c)
{
	if (!c) return 0;
	tll_config_ref(c->config_defaults);
	return c->config_defaults;
}

tll_stat_list_t * tll_channel_context_stat_list(tll_channel_context_t *c)
{
	if (!c) return nullptr;
	return c->stat_list;
}

const tll_scheme_t * tll_channel_context_scheme_load(tll_channel_context_t *c, const char *url, int len, int cache)
{
	if (!c || !url) return 0;
	return c->scheme_load(tll::string_view_from_c(url, len), cache);
}

int tll_channel_impl_register(tll_channel_context_t *ctx, const tll_channel_impl_t *impl, const char *name)
{
	if (!ctx) return EINVAL;
	return ctx->reg(impl, name?name:"", tll::Logger::Info);
}

int tll_channel_impl_unregister(tll_channel_context_t *ctx, const tll_channel_impl_t *impl, const char *name)
{
	if (!ctx) return EINVAL;
	return ctx->unreg(impl, name?name:"");
}

const tll_channel_impl_t * tll_channel_impl_get(const tll_channel_context_t *ctx, const char *name)
{
	if (!ctx || !name) return nullptr;
	auto lock = ctx->rlock();
	auto r = ctx->lookup(name);
	if (r == nullptr)
		return nullptr;
	if (!std::holds_alternative<const tll_channel_impl_t *>(*r))
		return nullptr;
	return std::get<const tll_channel_impl_t *>(*r);
}

int tll_channel_alias_register(tll_channel_context_t *ctx, const char *name, const char *url, int len)
{
	if (!ctx || !name || !url) return EINVAL;
	auto cfg = tll::Channel::Url::parse(string_view_from_c(url, len));
	if (!cfg) return EINVAL;
	return ctx->alias_reg(name, std::move(*cfg));
}

int tll_channel_alias_register_url(tll_channel_context_t *ctx, const char *name, const tll_config_t *cfg)
{
	if (!ctx || !name || !cfg) return EINVAL;
	return ctx->alias_reg(name, tll::ConstConfig(cfg).copy());
}

int tll_channel_alias_unregister(tll_channel_context_t *ctx, const char *name, const char *url, int len)
{
	if (!ctx || !name || !url) return EINVAL;
	auto cfg = tll::Channel::Url::parse(string_view_from_c(url, len));
	if (!cfg) return EINVAL;
	return ctx->alias_unreg(name, std::move(*cfg));
}


int tll_channel_alias_unregister_url(tll_channel_context_t *ctx, const char *name, const tll_config_t *cfg)
{
	if (!ctx || !name || !cfg) return EINVAL;
	return ctx->alias_unreg(name, tll::ConstConfig(cfg).copy());
}

int tll_channel_module_load_cfg(tll_channel_context_t *ctx, const char *module, const char * symbol, const tll_config_t * cfg)
{
	if (!ctx) return EINVAL;
	return ctx->load(module, symbol ? symbol : "", cfg ? tll::ConstConfig(cfg) : tll::ConstConfig());
}

int tll_channel_module_load(tll_channel_context_t *ctx, const char *module, const char * symbol)
{
	if (!ctx) return EINVAL;
	return ctx->load(module, symbol ? symbol : "", tll::ConstConfig());
}

tll_channel_t * tll_channel_new(tll_channel_context_t * ctx, const char *str, size_t len, tll_channel_t *master, const tll_channel_impl_t *impl)
{
	if (!str) return nullptr;
	return context(ctx)->init(string_view_from_c(str, len), master, impl);
}

tll_channel_t * tll_channel_new_url(tll_channel_context_t * ctx, const tll_config_t *curl, tll_channel_t *master, const tll_channel_impl_t *impl)
{
	if (!curl) return nullptr;
	const tll::Channel::Url url(const_cast<tll_config_t *>(curl));

	return context(ctx)->init(url, master, impl);
}

tll_channel_t * tll_channel_context_t::init(const tll::Channel::Url &_url, tll_channel_t *master, const tll_channel_impl_t * impl)
{
	tll::Channel::Url url = _url.copy();

	std::string url_str = std::string(url.proto()) + "://" + std::string(url.host());
	std::string url_short = url_str;
	std::set<std::string> url_keys;
	for (auto & p : url.browse("**")) {
		auto cvalue = p.second.get();
		auto value = cvalue.value_or("");
		if (p.first == "tll.proto" || p.first == "tll.host")
			continue;
		url_str += fmt::format(";{}={}", p.first, value);
		if (value.size() > 80)
			url_short += fmt::format(";{}={}...", p.first, value.substr(0, 80));
		else
			url_short += fmt::format(";{}={}", p.first, value);
		url_keys.emplace(p.first);
	}

	if (!impl) {
		auto lock = rlock();
		if (auto r = lookup(url); !r)
			return _log.fail(nullptr, "Failed to init channel {}: {}", url_short, r.error());
		else
			impl = *r;
	}

	{
		auto name = url.get("name");
		if (!name || *name == "")
			url.set("name", fmt::format("noname-{}", _noname_idx++));
	}

	enum DumpMode { Proto, Full };
	auto dump = url.getT("tll.init-log", Full, {{"proto", Proto}, {"full", Full}}).value_or(Full);

	auto internal = url.getT("tll.internal", false);
	if (!internal)
		return _log.fail(nullptr, "Invalid tll.internal parameter: {}", internal.error());

	if (!master && url.has("master")) {
		auto lock = rlock();
		auto pi = url.get("master");
		auto it = channels.find(*pi);
		if (it == channels.end())
			return _log.fail(nullptr, "Failed to create channel: master '{}' not found", *pi);
		master = it->second;
	}

	auto c = std::make_unique<tll_channel_t>();
	if (!c) return nullptr;

	std::set<const tll_channel_impl_t *> impllog;

	if (dump == Full)
		_log.info("Init channel {}", url_short);
	else
		_log.info("Init channel {}://...", url.proto());
	do {
		if (impl->version > TLL_CHANNEL_IMPL_VERSION_CURRENT)
			_log.warning("Impl version {} is in the future, last known is {}", impl->version, (int) TLL_CHANNEL_IMPL_VERSION_CURRENT);
		*c = {};
		c->context = this;
		c->impl = impl;
		_log.debug("Initialize channel with impl '{}'", c->impl->name);
		auto r = (*c->impl->init)(c.get(), url, master, this);
		if (r == EAGAIN && c->impl != nullptr && c->impl != impl) {
			_log.debug("Reinitialize channel with different impl '{}'", c->impl->name);
			if (impllog.find(c->impl) != impllog.end())
				return _log.fail(nullptr, "Detected loop in channel initialization");
			impllog.insert(impl);
			impl = c->impl;
			continue;
		} else if (r)
			return _log.fail(nullptr, "Failed to init channel {}", url_str);
		if (*internal)
			c->internal->caps |= caps::Custom;
		if (!c->internal)
			return _log.fail(nullptr, "Failed to init channel {}: NULL internal pointer", url_str);
		break;
	} while (true);

	if (!c->internal->logger) {
		(*c->impl->free)(c.get());
		return _log.fail(nullptr, "Channel {} without logger object, probably compiled with very old TLL", c->impl->name);
	}

	for (auto & k : tll::util::check_value_tree_nodes(url_keys))
		tll_logger_printf(c->internal->logger, TLL_LOGGER_ERROR, "Invalid url, key '%s' has both value and subtree", k.c_str());

	if (!*internal && c->internal->name) {
		auto lock = wlock();
		if (!channels.emplace(c->internal->name, c.get()).second)
			return _log.fail(nullptr, "Duplicate channel name: {}", c->internal->name);
		tll_config_set_config(config, c->internal->name, -1, c->internal->config, 0);
	}

	if (c->internal->stat) {
		_log.info("Register channel {} stat", c->internal->name);
		if (!c->internal->stat->name && c->internal->name) {
			_log.info("Set stat name for channel {}", c->internal->name);
			c->internal->stat->name = c->internal->name;
		} else
			_log.info("Stat name for channel {}: '{}'", c->internal->name, c->internal->stat->name);
		auto lock = wlock();
		auto version = c->internal->version < TLL_CHANNEL_INTERNAL_V2 ? TLL_STAT_BLOCK_V0 : TLL_STAT_BLOCK_V1;
		tll_stat_list_add_internal(stat_list, c->internal->stat, version);
	}

	tll_channel_context_ref(c->context);
	return c.release();
}

tll_state_t tll_channel_state(const tll_channel_t *c) { return c->internal->state; }
const char * tll_channel_name(const tll_channel_t *c) { return c->internal->name; }
unsigned tll_channel_caps(const tll_channel_t *c) { if (c->internal) return c->internal->caps; return 0; }
unsigned tll_channel_dcaps(const tll_channel_t *c) { if (c->internal) return c->internal->dcaps; return 0; }
int tll_channel_fd(const tll_channel_t *c) { if (c->internal) return c->internal->fd; return -1; }
tll_config_t * tll_channel_config(tll_channel_t *c) { if (!c->internal) return 0; tll_config_ref(c->internal->config); return c->internal->config; }
const tll_channel_list_t * tll_channel_children(const tll_channel_t *c) { if (!c->internal) return 0; return c->internal->children; }
tll_channel_context_t * tll_channel_context(const tll_channel_t *c) { return tll_channel_context_ref(c->context); }

void tll_channel_free(tll_channel_t *c)
{
	if (!c) return;
	std::string_view name = tll_channel_name(c);

	auto state = tll_channel_state(c);
	if (state != TLL_STATE_DESTROY && state != TLL_STATE_CLOSED)
		tll_channel_close(c, 1);

	if (c->internal->stat) {
		auto lock = c->context->wlock();
		c->context->stat_list.remove(c->internal->stat);
	}

	if ((tll_channel_caps(c) & caps::Custom) == 0) {
		auto lock = c->context->wlock();
		auto it = c->context->channels.find(name);
		if (it != c->context->channels.end() && it->second == c)
			c->context->channels.erase(it);

		auto cfg = c->context->config.sub(name);
		if (cfg == c->internal->config)
			c->context->config.unlink(name);
	}

	if (c->impl)
		(*c->impl->free)(c);
	tll_channel_context_free(c->context);
	// XXX: cleanup kids list
	delete c;
}

int tll_channel_process(tll_channel_t *c, long flags, int reserved)
{
	if (!c || !c->impl || !c->internal) return EINVAL;
	if (!tll::dcaps::need_process(c->internal->dcaps)) return EAGAIN;
	return (*c->impl->process)(c, flags, reserved);
}

int tll_channel_post(tll_channel_t *c, const tll_msg_t *msg, int flags)
{
	if (!c || !c->impl) return EINVAL;
	if (c->internal->dump)
		tll_channel_log_msg(c, nullptr, TLL_LOGGER_INFO, c->internal->dump, msg, "Post", 4);
	auto r = (*c->impl->post)(c, msg, flags);
	if (r) {
		tll_channel_log_msg(c, nullptr, TLL_LOGGER_ERROR, TLL_MESSAGE_LOG_FRAME, msg, "Failed to post", -1);
	} else if (msg->type == TLL_MESSAGE_DATA && c->internal->stat) {
		auto p = tll::stat::acquire(c->internal->stat);
		if (p) {
			auto f = (tll_channel_stat_t *) p->fields;
			f->tx.update(1);
			f->txb.update(msg->size);
			tll::stat::release(c->internal->stat, p);
		}
	}
	return r;
}

namespace {
inline void suspend(tll_channel_t *c)
{
	unsigned old = c->internal->dcaps;
	if (old & dcaps::Suspend)
		return;
	c->internal->dcaps |= dcaps::Suspend;

	tll_msg_t msg = {.type = TLL_MESSAGE_CHANNEL, .msgid = TLL_MESSAGE_CHANNEL_UPDATE};
	msg.data = &old;
	msg.size = sizeof(old);
	tll_channel_callback(c->internal, &msg);

	for (auto & i : tll::util::list_wrap(c->internal->children))
		suspend(i.channel);
}

inline void resume(tll_channel_t *c)
{
	if ((c->internal->dcaps & dcaps::SuspendPermanent) != 0)
		return;
	unsigned old = c->internal->dcaps;
	if ((old & dcaps::Suspend) == 0)
		return;

	c->internal->dcaps &= ~dcaps::Suspend;

	tll_msg_t msg = {.type = TLL_MESSAGE_CHANNEL, .msgid = TLL_MESSAGE_CHANNEL_UPDATE};
	msg.data = &old;
	msg.size = sizeof(old);
	tll_channel_callback(c->internal, &msg);

	for (auto & i : tll::util::list_wrap(c->internal->children))
		resume(i.channel);
}
}

int tll_channel_suspend(tll_channel_t *c)
{
	if (!c || !c->internal) return EINVAL;

	if (!(c->internal->dcaps & dcaps::Suspend))
		tll_logger_printf(c->internal->logger, TLL_LOGGER_DEBUG, "Suspend channel");
	c->internal->dcaps |= dcaps::SuspendPermanent;
	suspend(c);
	return 0;
}

int tll_channel_resume(tll_channel_t *c)
{
	if (!c || !c->internal) return EINVAL;

	if (c->internal->dcaps & dcaps::Suspend)
		tll_logger_printf(c->internal->logger, TLL_LOGGER_DEBUG, "Resume channel");
	c->internal->dcaps &= ~dcaps::SuspendPermanent;
	resume(c);
	return 0;
}

#define FORWARD_SAFE_ERR(func, err, c, ...)	\
{					\
	if (!c || !c->impl || !c->impl->func) return err;	\
	return (*c->impl->func)(c, ##__VA_ARGS__);          	\
}

#define FORWARD_SAFE(func, c, ...) FORWARD_SAFE_ERR(func, EINVAL, c, ##__VA_ARGS__)

int tll_channel_open(tll_channel_t *c, const char *str, size_t len)
{
	if (!c || !c->impl || !c->impl->open) return EINVAL;

	auto state = tll_channel_state(c);
	if (state != TLL_STATE_CLOSED) {
		tll_logger_printf(c->internal->logger, TLL_LOGGER_ERROR, "Open failed: invalid state %s", tll_state_str(state).data());
		return EINVAL;
	}

	if (!str || !len) {
		tll::Config cfg;
		return (*c->impl->open)(c, cfg);
	}
	auto r = tll::ConfigUrl::parse_props(string_view_from_c(str, len));
	if (!r) {
		tll_logger_printf(c->internal->logger, TLL_LOGGER_ERROR, "Invalid property string: %s", r.error().c_str());
		return EINVAL;
	}
	return (*c->impl->open)(c, *r);
}

int tll_channel_open_cfg(tll_channel_t *c, const tll_config_t *cfg)
{
	if (!c || !c->impl || !c->impl->open) return EINVAL;

	auto state = tll_channel_state(c);
	if (state != TLL_STATE_CLOSED) {
		tll_logger_printf(c->internal->logger, TLL_LOGGER_ERROR, "Open failed: invalid state %s", tll_state_str(state).data());
		return EINVAL;
	}

	if (!cfg) {
		tll::Config cfg;
		return (*c->impl->open)(c, cfg);
	}
	return (*c->impl->open)(c, cfg);
}

int tll_channel_close(tll_channel_t *c, int force)
{
	if (!c || !c->impl || !c->impl->close) return EINVAL;

	switch (tll_channel_state(c)) {
	case tll::state::Closed:
	case tll::state::Destroy:
		return 0;
	case tll::state::Closing:
		if (!force)
			return 0;
	default:
		break;
	}
	return (*c->impl->close)(c, force);
}

const tll_scheme_t * tll_channel_scheme(const tll_channel_t *c, int type)
	FORWARD_SAFE_ERR(scheme, NULL, c, type);

namespace {
using cb_pair_t = tll_channel_callback_pair_t;
int callback_add(cb_pair_t **c, unsigned &size, cb_pair_t *cb, bool fixed = false)
{
	auto end = *c + size;
	cb_pair_t * empty = nullptr;
	for (auto ptr = *c; ptr < end; ptr++) {
		if (!ptr->cb && !empty) {
			empty = ptr;
			continue;
		}
		if (ptr->cb == cb->cb && ptr->user == cb->user) {
			// Update mask, duplicate ok
			ptr->mask |= cb->mask;
			return 0;
		}
	}
	if (empty) {
		*empty = *cb;
		return 0;
	}
	auto l = (cb_pair_t *) realloc(*c, sizeof(cb_pair_t) * (size + 1));
	if (!l)
		return ENOMEM;
	l[size++] = *cb;
	*c = l;
	return 0;
}

size_t callback_shrink(cb_pair_t *c, size_t size)
{
	for (; size; size--) {
		if (c[size - 1].cb != nullptr)
			break;
	}
	return size;
}

int callback_del(cb_pair_t *c, unsigned &size, cb_pair_t *cb)
{
	for (auto ptr = c; ptr < c + size; ptr++) {
		if (ptr->cb != cb->cb || ptr->user != cb->user)
			continue;
		ptr->mask &= ~cb->mask;
		if (ptr->mask != 0)
			return 0;
		ptr->cb = nullptr;
		ptr->user = nullptr;
		ptr->mask = 0;
		size = callback_shrink(c, size);
		return 0;
	}
	return ENOENT;
}

}

int tll_channel_callback_add(tll_channel_t *c, tll_channel_callback_t cb, void *user, unsigned mask)
{
	if (!c || !cb) return EINVAL;
	tll::Logger _log(std::string("tll.channel.") + tll_channel_name(c));
	auto in = c->internal;
	tll_channel_callback_pair_t p = { cb, user, mask };
	if (mask & TLL_MESSAGE_MASK_DATA) {
		mask ^= TLL_MESSAGE_MASK_DATA;
		p.mask = TLL_MESSAGE_MASK_DATA;
		if (callback_add(&in->data_cb, in->data_cb_size, &p))
			return ENOMEM;
		_log.debug("Data callbacks (add): {}", in->data_cb_size);
		p.mask = mask;
		if (mask == 0)
			return 0;
	}

	return callback_add(&in->cb, in->cb_size, &p);
}

int tll_channel_callback_del(tll_channel_t *c, tll_channel_callback_t cb, void *user, unsigned mask)
{
	if (!c || !cb) return EINVAL;
	tll::Logger _log(std::string("tll.channel.") + tll_channel_name(c));
	auto in = c->internal;
	tll_channel_callback_pair_t p = { cb, user, mask };
	if (mask & TLL_MESSAGE_MASK_DATA) {
		p.mask = TLL_MESSAGE_MASK_DATA;
		mask ^= TLL_MESSAGE_MASK_DATA;
		callback_del(in->data_cb, in->data_cb_size, &p);
		_log.debug("Data callbacks (del): {}", in->data_cb_size);
		p.mask = mask;
		if (mask == 0)
			return 0;
	}

	return callback_del(in->cb, in->cb_size, &p);
}

tll_channel_t * tll_channel_get(const tll_channel_context_t *ctx, const char * name, int len)
{
	if (!ctx) return nullptr;
	return ctx->get(std::string_view(name, len));
}

int tll_channel_context_keyring(const struct tll_channel_context_t *ctx)
{
	if (!ctx)
		return 0;
	return ctx->keyring();
}
