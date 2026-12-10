/*
 * Copyright (c) 2019-2021 Pavel Shramov <shramov@mexmat.net>
 *
 * tll is free software; you can redistribute it and/or modify
 * it under the terms of the MIT license. See LICENSE for details.
 */

#include "gtest/gtest.h"

#include "tll/compat/filesystem.h"

#include "tll/channel/base.h"
#include "tll/channel/defer.h"
#include "tll/channel/logic.h"
#include "tll/channel/prefix.h"
#include "tll/channel/reopen.h"
#include "tll/channel/tagged.h"
#include "tll/compat/jthread.h"
#include "tll/processor/loop.h"
#include "tll/util/ownedmsg.h"

using namespace std::chrono_literals;

class Null : public tll::channel::Base<Null>
{
 public:
	static constexpr std::string_view channel_protocol() { return "null"; }

	int _init(const tll::Channel::Url &, tll::Channel *master) { return 0; }

	int _process(long timeout, int flags) { return EAGAIN; }
	int _post(const tll_msg_t *msg, int flags) { return 0; }
};

TLL_DEFINE_IMPL(Null);

class Echo : public tll::channel::Base<Echo>
{
 public:
	static constexpr std::string_view channel_protocol() { return "echo"; }
	static constexpr auto open_policy() { return OpenPolicy::Manual; }
	static constexpr auto close_policy() { return ClosePolicy::Long; }

	std::optional<const tll_channel_impl_t *> _init_replace(const tll::Channel::Url &url, tll::Channel *master)
	{
		auto null = url.getT("null", false);
		if (null && *null)
			return &Null::impl;
		return nullptr;
	}

	int _open(const tll::ConstConfig &) { return 0; }
	int _close(bool force) { return 0; }

	int _post(const tll_msg_t *msg, int flags) { return _callback(msg); }
	int _process(long timeout, int flags)
	{
		if (state() == tll::state::Opening) {
			state(tll::state::Active);
			return 0;
		}
		if (state() == tll::state::Closing) {
			return tll::channel::Base<Echo>::_close();
		}
		return EAGAIN;
	}
};

TLL_DEFINE_IMPL(Echo);

class Prefix : public tll::channel::Prefix<Prefix>
{
 public:
	static constexpr std::string_view channel_protocol() { return "prefix+"; }
};

TLL_DEFINE_IMPL(Prefix);

class PrefixFail : public tll::channel::Prefix<PrefixFail>
{
 public:
	static constexpr std::string_view channel_protocol() { return "fail+"; }

	int _post(const tll_msg_t * msg, int flags)
	{
		state(tll::state::Error);
		return 0;
	}
};

TLL_DEFINE_IMPL(PrefixFail);

class Reopen : public tll::channel::Reopen<Reopen>
{
	std::unique_ptr<tll::Channel> _child;

 public:
	using Base = tll::channel::Reopen<Reopen>;

	static constexpr std::string_view channel_protocol() { return "reopen"; }
	static constexpr auto process_policy() { return ProcessPolicy::Never; }

	int _init(const tll::Channel::Url &url, tll::Channel *master)
	{
		auto curl = url.getT<tll::Channel::Url>("child");
		if (!curl)
			return _log.fail(EINVAL, "Invalid child url: {}", curl.error());
		curl->set("name", fmt::format("{}/child", name));
		curl->set("tll.internal", "yes");
		_child = context().channel(*curl);
		if (!_child)
			return _log.fail(EINVAL, "Failed to initalize child channel");
		_reopen_reset(_child.get());
		_child_add(_child.get(), "tcp");
		return Base::_init(url, master);
	}
};

TLL_DEFINE_IMPL(Reopen);

class ReopenChild : public tll::channel::Base<ReopenChild>
{
 public:
	static constexpr std::string_view channel_protocol() { return "reopen-child"; }
	static constexpr auto open_policy() { return OpenPolicy::Manual; }
	static constexpr auto process_policy() { return ProcessPolicy::Never; }

	int post(const tll_msg_t *msg, int flags) // Override Base::post
	{
		if (msg->type == TLL_MESSAGE_CONTROL)
			state((tll_state_t) msg->msgid);
		return 0;
	}
};

TLL_DEFINE_IMPL(ReopenChild);

class Logic : public tll::channel::Logic<Logic>
{
 public:
	static constexpr std::string_view channel_protocol() { return "logic"; }

	int logic(const tll::Channel * c, const tll_msg_t *msg)
	{
		if (msg->seq % 2 == 1)
			return _log.fail(EINVAL, "Odd seq: {}", msg->seq);
		return 0;
	}
};

TLL_DEFINE_IMPL(Logic);

class Tagged : public tll::channel::Tagged<Tagged, tll::channel::Input>
{
 public:
	static constexpr std::string_view channel_protocol() { return "tagged"; }

	int callback_tag(tll::channel::TaggedChannel<tll::channel::Input> * c, const tll_msg_t *msg)
	{
		if (msg->seq % 2 == 1)
			return _log.fail(EINVAL, "Odd seq: {}", msg->seq);
		return 0;
	}
};

TLL_DEFINE_IMPL(Tagged);

TEST(Channel, Register)
{
	auto cfg = tll::Config();
	auto ctx = tll::channel::Context(cfg);

	ASSERT_EQ(ctx.channel("echo://;name=echo"), nullptr);
	ASSERT_EQ(ctx.reg(&Echo::impl), 0);
	ASSERT_NE(ctx.reg(&Echo::impl), 0);

	ASSERT_EQ(ctx.channel("alias://;name=alias"), nullptr);
	ASSERT_EQ(ctx.reg(&Echo::impl, "alias"), 0);
	auto c = ctx.channel("alias://;name=alias");
	ASSERT_NE(c.get(), nullptr);
	ASSERT_EQ(c->internal->version, TLL_CHANNEL_INTERNAL_VERSION_CURRENT);
	c.reset();

	ASSERT_EQ(ctx.unreg(&Echo::impl, "alias"), 0);
	ASSERT_EQ(ctx.channel("alias://;name=echo").get(), nullptr);
	c = ctx.channel("echo://;name=echo");
	ASSERT_NE(c.get(), nullptr);
	c.reset();

	ASSERT_EQ(ctx.channel("prefix+echo://;name=echo"), nullptr);
	ASSERT_EQ(ctx.reg(&Prefix::impl), 0);

	c = ctx.channel("prefix+echo://;name=echo");
	ASSERT_NE(c.get(), nullptr);
	c.reset();

	ASSERT_EQ(ctx.unreg(&Echo::impl), 0);
	ASSERT_NE(ctx.unreg(&Echo::impl), 0);
}

void _test_channel(tll::channel::Context &ctx, std::string_view url, const tll_channel_impl_t * impl, std::string_view eurl = "")
{
	if (eurl.empty())
		eurl = url;

	auto process = [](tll::Channel *c) {
		if (c->children()) { // Prefix test
			return static_cast<tll::Channel *>(c->children()->channel)->process();
		} else
			return c->process();
	};

	auto c = ctx.channel(url);
	ASSERT_NE(c.get(), nullptr);
	ASSERT_EQ(c->impl, impl);
	ASSERT_EQ(c->state(), tll::state::Closed);
	ASSERT_EQ(c->open(), 0);
	ASSERT_EQ(c->state(), tll::state::Opening);
	ASSERT_EQ(process(c.get()), 0);
	ASSERT_EQ(c->state(), tll::state::Active);
	ASSERT_EQ(process(c.get()), EAGAIN);

	auto cfg = c->config();
	ASSERT_EQ(std::string(cfg.get("state").value_or("")), "Active");
	ASSERT_EQ(tll::conv::to_string(tll::Channel::Url(*cfg.sub("init"))), eurl);

	tll_msg_t msg = { TLL_MESSAGE_DATA };
	msg.seq = 100;

	long long rseq = 0;
	//auto rlambda = [&rseq](const tll::Channel *c, const tll_msg_t *m, void *) -> int { rseq = m->seq; return 0; };
	auto rlambda = [](const tll_channel_t *, const tll_msg_t *m, void * user) -> int { *(long long *) user = m->seq; return 0; };

	c->callback_add(rlambda, &rseq);

	c->post(&msg);
	ASSERT_EQ(rseq, msg.seq);

	c->close();
	ASSERT_EQ(c->state(), tll::state::Closing);
	process(c.get());
	ASSERT_EQ(c->state(), tll::state::Closed);
}

TEST(Channel, Echo)
{
	auto ctx = tll::channel::Context(tll::Config());

	ASSERT_EQ(ctx.reg(&Echo::impl), 0);

	_test_channel(ctx, "echo://;name=echo", &Echo::impl);
}

TEST(Channel, PrefixEcho)
{
	auto ctx = tll::channel::Context(tll::Config());

	ASSERT_EQ(ctx.reg(&Echo::impl), 0);
	ASSERT_EQ(ctx.reg(&Prefix::impl), 0);

	return _test_channel(ctx, "prefix+echo://;name=echo", &Prefix::impl);
}

TEST(Channel, AliasEcho)
{
	auto ctx = tll::channel::Context(tll::Config());

	ASSERT_EQ(ctx.alias_reg("null", "zero://"), EEXIST);
	ASSERT_EQ(ctx.alias_reg("alias", "echo://"), ENOENT);
	ASSERT_EQ(ctx.alias_reg("alias", "echo://host"), EINVAL);
	ASSERT_EQ(ctx.alias_reg("alias", "echo://;name=name"), EINVAL);

	ASSERT_EQ(ctx.reg(&Echo::impl), 0);
	ASSERT_EQ(ctx.alias_reg("alias", "echo://"), 0);
	ASSERT_EQ(ctx.alias_reg("alias", "echo://"), EEXIST);

	return _test_channel(ctx, "alias://;name=echo", &Echo::impl, "echo://;name=echo");
}

TEST(Channel, AliasPrefix)
{
	auto ctx = tll::channel::Context(tll::Config());

	ASSERT_EQ(ctx.reg(&Echo::impl), 0);
	ASSERT_EQ(ctx.reg(&Prefix::impl), 0);

	ASSERT_EQ(ctx.alias_reg("alias+", "prefix+://"), 0);
	ASSERT_EQ(ctx.alias_reg("other", "echo://"), 0);

	return _test_channel(ctx, "alias+other://;name=echo", &Prefix::impl, "prefix+other://;name=echo");
}

TEST(Channel, AliasIndirect)
{
	auto ctx = tll::channel::Context(tll::Config());

	ASSERT_EQ(ctx.reg(&Echo::impl), 0);
	ASSERT_EQ(ctx.reg(&Prefix::impl), 0);

	ASSERT_EQ(ctx.alias_reg("other+", "prefix+://"), 0);
	ASSERT_EQ(ctx.alias_reg("alias", "other+echo://"), 0);

	return _test_channel(ctx, "alias://;name=echo", &Prefix::impl, "prefix+echo://;name=echo");
}

TEST(Channel, AliasNull)
{
	auto ctx = tll::channel::Context(tll::Config());

	ASSERT_EQ(ctx.reg(&Echo::impl), 0);
	ASSERT_EQ(ctx.alias_reg("alias", "echo://;null=yes"), 0);

	auto c = ctx.channel("alias://;name=alias");
	ASSERT_NE(c.get(), nullptr);
	ASSERT_EQ(c->impl, &Null::impl);
	ASSERT_EQ(tll::conv::to_string(tll::Channel::Url(*c->config().sub("init"))), "echo://;name=alias;null=yes");
}

TEST(Channel, InitReplace)
{
	auto ctx = tll::channel::Context(tll::Config());

	ASSERT_EQ(ctx.reg(&Echo::impl), 0);

	auto c = ctx.channel("echo://;name=echo-null;null=yes");
	ASSERT_NE(c.get(), nullptr);
	ASSERT_EQ(c->impl, &Null::impl);

	ASSERT_EQ(c->state(), tll::state::Closed);
	ASSERT_EQ(c->open(), 0);
	ASSERT_EQ(c->state(), tll::state::Active);
	ASSERT_EQ(c->process(), EAGAIN);
}

int poll_for(tll::Channel * c, tll::duration timeout = std::chrono::seconds(1))
{
	auto start = tll::time::now();
	while (tll::time::now() < start + timeout) {
		auto r = c->process();
		if (r != EAGAIN)
			return r;
		usleep(100);
	}
	return ETIMEDOUT;
}

class Accum
{
	std::unique_ptr<tll::Channel> _ptr;
public:
	using data_t = std::vector<tll::util::OwnedMessage>;
	data_t result;

	Accum(std::unique_ptr<tll::Channel> && ptr, unsigned mask = TLL_MESSAGE_MASK_ALL) : _ptr(std::move(ptr))
	{
		if (!_ptr)
			return;
		_ptr->callback_add([](const tll_channel_t *, const tll_msg_t *m, void * user) -> int { static_cast<data_t *>(user)->emplace_back(m); return 0; }, &result, mask);
	}

	~Accum() { reset(); }

	void reset(){ _ptr.reset(); }

	tll::Channel * operator -> () { return get(); }
	const tll::Channel * operator -> () const { return get(); }

	tll::Channel * get() { return _ptr.get(); }
	const tll::Channel * get() const { return _ptr.get(); }

	operator bool () const { return _ptr.get() != nullptr; }
};

TEST(Channel, PrefixFail)
{
	auto ctx = tll::channel::Context(tll::Config());

	ASSERT_EQ(ctx.reg(&PrefixFail::impl), 0);

	Accum c = { ctx.channel("fail+zero://;name=fail;dump=frame;zero.dump=frame"), TLL_MESSAGE_MASK_DATA };
	ASSERT_TRUE(c);
	ASSERT_NE(c->children(), nullptr);

	auto loop = tll::processor::Loop();
	ASSERT_EQ(loop.init(tll::Config()), 0);
	loop.add(c.get());

	c->open();
	ASSERT_EQ(c->state(), tll::state::Active);

	ASSERT_EQ(c.result.size(), 0);
	loop.step(1ms);
	ASSERT_EQ(c.result.size(), 1);

	{
		tll_msg_t m = {};
		c->post(&m);
	}

	ASSERT_EQ(c->state(), tll::state::Error);

	loop.step(1ms);
	EXPECT_EQ(c.result.size(), 1);

	c->close();

	ASSERT_EQ(c->state(), tll::state::Closed);
	ASSERT_EQ(tll_channel_state(c->children()->channel), tll::state::Closed);
}

TEST(Channel, Tcp)
{
	auto ctx = tll::channel::Context(tll::Config());
	Accum s = ctx.channel("tcp://./test-tcp.sock;mode=server;name=server;dump=yes");
	ASSERT_NE(s.get(), nullptr);

	{
		auto socket = std::filesystem::path("./test-tcp.sock");
		if (std::filesystem::exists(socket))
			std::filesystem::remove(socket);
	}

	s->open();

	ASSERT_EQ(s->state(), tll::state::Active);

	ASSERT_NE(s->children(), nullptr); // Only one server socket
	ASSERT_EQ(s->children()->next, nullptr);
	auto socket = static_cast<tll::Channel *>(s->children()->channel);

	Accum c0 = ctx.channel("tcp://./test-tcp.sock;mode=client;name=c0;dump=yes");
	Accum c1 = ctx.channel("tcp://./test-tcp.sock;mode=client;name=c1;dump=yes");
	ASSERT_NE(c0.get(), nullptr);
	ASSERT_NE(c1.get(), nullptr);

	c0->open();

	ASSERT_EQ(s->children()->next, nullptr);
	ASSERT_EQ(poll_for(socket), 0);
	ASSERT_NE(s->children()->next, nullptr);

	auto s0 = static_cast<tll::Channel *>(s->children()->next->channel);

	if (c0->state() == tll::state::Opening) { // Unix socket connects immediately
		ASSERT_EQ(poll_for(c0.get()), 0);
		ASSERT_EQ(c0->state(), tll::state::Active);
	}

	c1->open();

	ASSERT_EQ(s->children()->next->next, nullptr);
	ASSERT_EQ(poll_for(socket), 0);
	ASSERT_NE(s->children()->next->next, nullptr);

	auto s1 = static_cast<tll::Channel *>(s->children()->next->next->channel);

	if (c1->state() == tll::state::Opening) { // Unix socket connects immediately
		ASSERT_EQ(poll_for(c1.get()), 0);
		ASSERT_EQ(c1->state(), tll::state::Active);
	}

	ASSERT_EQ(s0->process(), EAGAIN);
	ASSERT_EQ(s1->process(), EAGAIN);

	tll_msg_t m = {};
	m.seq = 1;
	m.data = "xxx";
	m.size = 3;

	s.result.clear();
	c0.result.clear();
	c1.result.clear();

	ASSERT_EQ(c0->post(&m), 0);

	ASSERT_EQ(s.result.size(), 0u);

	{
		ASSERT_EQ(poll_for(s0), 0);
		ASSERT_EQ(s.result.size(), 1u);
		auto & m = s.result.front();
		ASSERT_EQ(m.type, TLL_MESSAGE_DATA);
		ASSERT_EQ(m.seq, 1);
		ASSERT_EQ(std::string_view((char *) m.data, m.size), "xxx");
	}

	c0->process();
	c1->process();

	ASSERT_EQ(c0.result.size(), 0u);
	ASSERT_EQ(c1.result.size(), 0u);

	s.result[0].seq = 10;
	ASSERT_EQ(s->post(&s.result[0]), 0);

	ASSERT_EQ(poll_for(c0.get()), 0);

	{
		ASSERT_EQ(c0.result.size(), 1u);
		auto & m = c0.result.front();
		ASSERT_EQ(m.type, TLL_MESSAGE_DATA);
		ASSERT_EQ(m.seq, 10);
		ASSERT_EQ(std::string_view((char *) m.data, m.size), "xxx");
	}

	c0->process();
	c1->process();

	ASSERT_EQ(c1.result.size(), 0u);
}

TEST(Channel, Reopen)
{
	auto ctx = tll::channel::Context(tll::Config());
	ASSERT_EQ(ctx.reg(&Reopen::impl), 0);
	ASSERT_EQ(ctx.reg(&ReopenChild::impl), 0);
	Accum s = ctx.channel("reopen://;child=reopen-child://;reopen-timeout-min=100us;reopen-timeout-max=3s;reopen-active-min=100us;open-timeout=0s;name=reopen");
	ASSERT_NE(s.get(), nullptr);

	s->open();

	ASSERT_EQ(s->state(), tll::state::Active);

	ASSERT_NE(s->children(), nullptr);
	ASSERT_NE(s->children()->next, nullptr);
	ASSERT_EQ(s->children()->next->next, nullptr);

	auto c = static_cast<tll::Channel *>(s->children()->channel);
	auto timer = static_cast<tll::Channel *>(s->children()->next->channel);

	tll_msg_t msg = {};
	msg.type = TLL_MESSAGE_CONTROL;
	msg.msgid = tll::state::Error;

	ASSERT_NE(c, nullptr);
	ASSERT_NE(timer, nullptr);

	ASSERT_STREQ(c->name(), "reopen/child");
	ASSERT_EQ(c->state(), tll::state::Opening);

	ASSERT_STREQ(timer->name(), "reopen/reopen-timer");
	ASSERT_EQ(timer->state(), tll::state::Active);
	ASSERT_EQ(timer->dcaps(), 0u);

	c->post(&msg);
	ASSERT_EQ(c->state(), tll::state::Error);
	ASSERT_NE(timer->dcaps() & tll::dcaps::Process, 0u);

	usleep(1);
	timer->process();
	ASSERT_EQ(c->state(), tll::state::Closed);
	ASSERT_NE(timer->dcaps() & tll::dcaps::Process, 0u);

	usleep(100);
	timer->process();
	ASSERT_EQ(c->state(), tll::state::Opening);

	s->close();
	ASSERT_EQ(c->state(), tll::state::Closed);

	s->open();
	ASSERT_EQ(c->state(), tll::state::Opening);

	msg.msgid = tll::state::Active;
	ASSERT_EQ(c->post(&msg), 0);
	ASSERT_EQ(c->state(), tll::state::Active);

	msg.msgid = tll::state::Error;
	ASSERT_EQ(c->post(&msg), 0);
	ASSERT_EQ(c->state(), tll::state::Error);
	ASSERT_NE(timer->dcaps() & tll::dcaps::Process, 0u);

	usleep(1);
	timer->process();
	ASSERT_EQ(c->state(), tll::state::Closed);
	ASSERT_NE(timer->dcaps() & tll::dcaps::Process, 0u);

	usleep(100);
	timer->process();
	ASSERT_EQ(c->state(), tll::state::Opening);

	msg.msgid = tll::state::Active;
	ASSERT_EQ(c->post(&msg), 0);
	ASSERT_EQ(c->state(), tll::state::Active);

	usleep(100);

	c->close();
	ASSERT_NE(timer->dcaps() & tll::dcaps::Process, 0u);

	usleep(1);
	timer->process();
	ASSERT_EQ(c->state(), tll::state::Opening);
	ASSERT_EQ(timer->dcaps() & tll::dcaps::Process, 0u);
}

TEST(Channel, ReopenOpenTimeout)
{
	auto ctx = tll::channel::Context(tll::Config());
	ASSERT_EQ(ctx.reg(&Reopen::impl), 0);
	ASSERT_EQ(ctx.reg(&ReopenChild::impl), 0);
	Accum s = ctx.channel("reopen://;child=reopen-child://;reopen-timeout-min=100us;reopen-active-min=100us;open-timeout=100us;name=reopen");
	ASSERT_NE(s.get(), nullptr);

	auto c = static_cast<tll::Channel *>(s->children()->channel);
	auto timer = static_cast<tll::Channel *>(s->children()->next->channel);

	ASSERT_STREQ(c->name(), "reopen/child");
	ASSERT_STREQ(timer->name(), "reopen/reopen-timer");

	tll_msg_t msg = {};
	msg.type = TLL_MESSAGE_CONTROL;
	msg.msgid = tll::state::Error;

	for (auto i = 0; i < 2; i++) {
		s->open();
		ASSERT_EQ(s->state(), tll::state::Active);

		ASSERT_EQ(c->state(), tll::state::Opening);

		ASSERT_EQ(timer->state(), tll::state::Active);
		ASSERT_NE(timer->dcaps() & tll::dcaps::Process, 0u);

		usleep(100);
		timer->process();
		ASSERT_EQ(c->state(), tll::state::Closed);
		ASSERT_NE(timer->dcaps() & tll::dcaps::Process, 0u);

		usleep(100);
		timer->process();
		ASSERT_EQ(c->state(), tll::state::Opening);

		c->post(&msg);
		ASSERT_EQ(c->state(), tll::state::Error);

		usleep(1);
		timer->process();

		ASSERT_EQ(c->state(), tll::state::Closed);

		s->close();
		ASSERT_EQ(c->state(), tll::state::Closed);
	}
}

TEST(Channel, ReopenInternal)
{
	using namespace tll::state;
	using Action = tll::channel::ReopenData::Action;

	auto ctx = tll::channel::Context(tll::Config());
	auto channel = ctx.channel("null://;name=null");

	tll::Logger log("test.reopen");
	tll::channel::ReopenData reopen;
	reopen.timeout_min = 1ms;
	reopen.timeout_max = 10s;
	reopen.timeout_open = 100us;
	reopen.timeout_tremble = 200us;
	reopen.channel = channel.get();

	auto now = tll::time_point(tll::duration(1000));

	// Test open timeout
	reopen.on_state(Opening, now);
	ASSERT_EQ(reopen.next - now, reopen.timeout_open);
	ASSERT_EQ(reopen.on_timer(log, reopen.next - 10ns), Action::None);
	ASSERT_EQ(reopen.on_timer(log, reopen.next), Action::Close);

	reopen.on_state(Active, now);
	ASSERT_EQ(reopen.active_ts, now);
	ASSERT_FALSE(reopen.pending());

	reopen.on_state(Error, now + 1ns); // Less then open timeout
	ASSERT_EQ(reopen.next - now, 1ns); // On error Close action is scheduled
	ASSERT_EQ(reopen.on_timer(log, now), Action::Close);

	reopen.on_state(Closing, now);
	ASSERT_TRUE(reopen.pending());
	ASSERT_EQ(reopen.next - now, reopen.timeout_close);
	reopen.on_state(Closed, now);
	ASSERT_EQ(reopen.next - now, reopen.timeout_min);

	reopen.on_state(Opening, now);
	reopen.on_state(Active, now);
	reopen.on_state(Closing, now + 1ns); // Less then tremble
	reopen.on_state(Closed, now);
	ASSERT_EQ(reopen.next - now, 2 * reopen.timeout_min);

	reopen.on_state(Opening, now);
	reopen.on_state(Error, now); // Error in open
	reopen.on_state(Closing, now);
	reopen.on_state(Closed, now);
	ASSERT_EQ(reopen.next - now, 4 * reopen.timeout_min);

	reopen.on_state(Opening, now);
	reopen.on_state(Active, now);
	reopen.on_state(Error, now + 2 * reopen.timeout_tremble); // Error after long activity
	reopen.on_state(Closing, now);
	reopen.on_state(Closed, now);
	ASSERT_EQ(reopen.next - now, 0ns);

	reopen.on_state(Opening, now);
	reopen.on_state(Active, now);
	reopen.on_state(Closing, now + 2 * reopen.timeout_tremble); // Close after long activity
	reopen.on_state(Closed, now + 1ns);
	ASSERT_EQ(reopen.next - now, 1ns);
}

template <typename Logic>
void _test_logic()
{
	auto ctx = tll::channel::Context(tll::Config());
	ASSERT_EQ(ctx.reg(&Logic::impl), 0);

	auto im = ctx.channel("direct://;name=master");
	ASSERT_TRUE(im);
	auto in = ctx.channel("direct://;name=input", im.get());
	ASSERT_TRUE(in);
	auto logic = ctx.channel("logic://;name=logic;tll.channel.input=input", nullptr, &Logic::impl);
	ASSERT_TRUE(logic);

	ASSERT_EQ(im->open(), 0);
	ASSERT_EQ(in->open(), 0);
	ASSERT_EQ(logic->open(), 0);

	tll_msg_t msg = { .type = TLL_MESSAGE_DATA, .msgid = 10, .seq = 10 };
	msg.data = "body";
	msg.size = 4;

	im->post(&msg);

	ASSERT_EQ(logic->state(), tll::state::Active);
	msg.seq = 11;
	im->post(&msg);
	ASSERT_EQ(logic->state(), tll::state::Error);
}

TEST(Channel, Logic)
{
	_test_logic<Logic>();
}

TEST(Channel, Tagged)
{
	_test_logic<Tagged>();
}

void mem_write_thread(std::stop_token stop, tll::Channel * channel, size_t count, std::atomic<bool> &done)
{
	std::array<unsigned char, 256> buf;
	tll_msg_t msg = {
		.type = TLL_MESSAGE_DATA,
		.data = buf.data(),
		.size = buf.size(),
	};
	while (count-- && !stop.stop_requested()) {
		if (count % 10 == 0)
			std::this_thread::yield();
		for (auto & c : buf)
			c = (unsigned char) msg.seq;
		msg.size = (msg.seq * 97) % buf.size();
		while (channel->post(&msg) == EAGAIN && !stop.stop_requested()) {}
		msg.seq++;
	}
	done = true;
}

TEST(Channel, MemProcessRace)
{
	using namespace std::chrono;
	tll::stat::OwnedList list;
	size_t count = 10000;
	std::atomic<bool> done = false;

	auto ctx = tll::channel::Context(tll::Config());
	auto server = ctx.channel("mem://;size=128kb;dir=r;name=server");
	auto client = ctx.channel("mem://;name=mem-race-client", server.get());

	struct Checker {
		std::string error;
		long long seq = 0;

		int callback(const tll::Channel *, const tll_msg_t * msg)
		{
			if (msg->seq != seq)
				error = fmt::format("Invalid seq: {}, expected {}", msg->seq, seq);
			seq++;
			return 0;
		}
	} checker;
	server->callback_add<Checker, &Checker::callback>(&checker, TLL_MESSAGE_MASK_DATA);

	ASSERT_EQ(server->open(), 0);
	ASSERT_EQ(client->open(), 0);

	ASSERT_EQ(server->state(), tll::state::Active);
	ASSERT_EQ(client->state(), tll::state::Active);

	// Silence EAGAIN post errors
	tll::Logger::set("tll.channel.mem-race-client", tll::Logger::Critical);

	std::optional<std::jthread> thread {std::in_place, mem_write_thread, client.get(), count, std::ref(done)};

	auto end = steady_clock::now() + 100ms;
	while (!done.load(std::memory_order_relaxed) && checker.error.empty() && steady_clock::now() < end) {
		auto r = server->process();
		if (r != 0 && r != EAGAIN) {
			EXPECT_EQ(r, 0) << "Error in process";
			break;
		}
	}

	EXPECT_EQ(checker.error, "");

	thread = std::nullopt;
	ASSERT_EQ(done.load(), true);
}

class Edge : public tll::channel::Base<Edge>
{
 public:
	static constexpr std::string_view channel_protocol() { return "edge"; }
	static constexpr auto process_api_version() { return ProcessAPI::Void; }

	int _init(const tll::Channel::Url &, tll::Channel *master) { return 0; }
	int _open(const tll::ConstConfig &)
	{
#ifdef __linux__
		if (auto fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); fd == -1)
			return _log.fail(EINVAL, "Failed to create eventfd: {}", strerror(errno));
		else
			_update_fd(fd);
		_dcaps_poll(tll::dcaps::CPOLLIN | tll::dcaps::CPOLLET);
#else
		return _log.fail(ENOSYS, "Eventfd not supported");
#endif
		return 0;
	}

	int _close()
	{
		if (auto fd = _update_fd(-1); fd != -1)
			::close(fd);
		return 0;
	}

	int _post(const tll_msg_t *msg, int flags)
	{
#ifdef __linux__
		eventfd_write(fd(), 1);
#endif
		return 0;
	}

	int _process()
	{
		tll_msg_t m = { .type = TLL_MESSAGE_DATA };
		_callback_data(&m);
		return 0;
	}
};

TLL_DEFINE_IMPL(Edge);

TEST(Channel, Edge)
{
#ifndef __linux__
	GTEST_SKIP() << "Unsupported system";
#endif

	auto ctx = tll::channel::Context(tll::Config());
	ctx.reg(&Edge::impl);
	auto c = ctx.channel("edge://;name=edge;dump=frame");

	size_t count = 0;
	c->callback_add([](auto, auto, void * user) -> int { ++*(size_t *)user; return 0; }, &count, TLL_MESSAGE_MASK_DATA);

	std::vector<tll::processor::Loop> loops(4);
	for (auto & l : loops) {
		ASSERT_EQ(l.init(tll::Config()), 0);
		l.add(c.get());
	}

	ASSERT_EQ(c->open(), 0);
	ASSERT_EQ(c->state(), tll::state::Active);
	ASSERT_EQ(c->dcaps() & tll::dcaps::CPOLLMASK, tll::dcaps::CPOLLIN | tll::dcaps::CPOLLET);

	tll_msg_t m = { .type = TLL_MESSAGE_DATA };
	ASSERT_EQ(c->post(&m), 0);
	ASSERT_EQ(count, 0);

	for (auto i = 0; i < 3; i++) {
		for (auto & l : loops)
			l.step(10us);
		ASSERT_EQ(count, loops.size());
	}

	ASSERT_EQ(c->post(&m), 0);
	ASSERT_EQ(c->post(&m), 0);

	for (auto i = 0; i < 3; i++) {
		for (auto & l : loops)
			l.step(10us);
		ASSERT_EQ(count, 2 * loops.size());
	}
}

TEST(Channel, PrefixClose)
{
	auto cfg = tll::Config();
	auto ctx = tll::channel::Context(cfg);

	ASSERT_EQ(ctx.reg(&Prefix::impl), 0);

	auto c = ctx.channel("prefix+file:///nonexistent;name=prefix");
	ASSERT_NE(c.get(), nullptr);

	c->callback_add([](const tll_channel_t *, const tll_msg_t *m, void * user) -> int { if (m->msgid == tll::state::Error) static_cast<tll::Channel *>(user)->close(); return 0; }, c.get(), TLL_MESSAGE_MASK_STATE);

	ASSERT_NE(c->open(), 0);
	ASSERT_EQ(c->state(), tll::state::Closed);
}

class Defer : public tll::channel::Base<Defer>
{
	tll::channel::DeferFunc _defer;
 public:
	static constexpr std::string_view channel_protocol() { return "defer"; }
	static constexpr auto process_policy() { return ProcessPolicy::Custom; }

	int _init(const tll::Channel::Url &cfg, tll::Channel *master)
	{
		_defer.init(&internal);
		return Base::_init(cfg, master);
	}

	int _open(const tll::ConstConfig &) { return 0; }
	int _close()
	{
		_defer.close();
		return 0;
	}

	int _post(const tll_msg_t *msg, int flags)
	{
		auto seq = msg->seq;
		_defer.defer([this, seq]() {
				tll_msg_t msg { .seq = seq };
				_callback_data(&msg);
				return 0;
		});
		return 0;
	}

	int _process(long timeout, int flags)
	{
		return _defer.process();
	}
};

TLL_DEFINE_IMPL(Defer);

TEST(Channel, Defer)
{
	auto cfg = tll::Config();
	auto ctx = tll::channel::Context(cfg);

	ASSERT_EQ(ctx.reg(&Defer::impl), 0);

	Accum c = { ctx.channel("defer://;name=defer;dump=yes"), TLL_MESSAGE_MASK_DATA };
	ASSERT_TRUE(c);

	ASSERT_EQ(c->open(), 0);
	ASSERT_EQ(c->state(), tll::state::Active);

	tll_msg_t msg { .seq = 100 };

	ASSERT_EQ(c->dcaps(), 0);
	ASSERT_EQ(c->post(&msg), 0);
	ASSERT_EQ(c->dcaps(), tll::dcaps::Process | tll::dcaps::Pending);

	msg.seq = 200;
	ASSERT_EQ(c->post(&msg), 0);
	ASSERT_EQ(c->dcaps(), tll::dcaps::Process | tll::dcaps::Pending);

	ASSERT_EQ(c.result.size(), 0);

	c->process();
	ASSERT_EQ(c->dcaps(), 0);
	ASSERT_EQ(c.result.size(), 2);
	ASSERT_EQ(c.result[0].seq, 100);
	ASSERT_EQ(c.result[1].seq, 200);

	msg.seq = 300;
	c->close();
	ASSERT_EQ(c->open(), 0);
	ASSERT_EQ(c->dcaps(), 0);
	c->process();
	ASSERT_EQ(c->dcaps(), 0);
	ASSERT_EQ(c.result.size(), 2);
}

TEST(Channel, Loop)
{
	auto ctx = tll::channel::Context(tll::Config());
	Accum c0 { ctx.channel("zero://;name=c0;dump=frame;pending=no"), TLL_MESSAGE_MASK_DATA };
	Accum c1 { ctx.channel("zero://;name=c1;dump=frame;pending=no"), TLL_MESSAGE_MASK_DATA };
	ASSERT_NE(c0.get(), nullptr);
	ASSERT_NE(c1.get(), nullptr);

	auto loop = tll::processor::Loop();
	{
		auto cfg = tll::Config();
		cfg.set("poll", "no");
		ASSERT_EQ(loop.init(cfg), 0);
	}

	c0->open();
	c1->open();

	ASSERT_EQ(c0.result.size(), 0);
	ASSERT_EQ(c1.result.size(), 0);

	ASSERT_EQ(loop.add(c0.get()), 0);

	loop.step(1us);

	ASSERT_EQ(c0.result.size(), 1);
	ASSERT_EQ(c1.result.size(), 0);

	ASSERT_EQ(loop.add(c0.get()), 0);
	ASSERT_EQ(loop.add(c1.get()), 0);

	loop.step(1us);

	ASSERT_EQ(c0.result.size(), 2);
	ASSERT_EQ(c1.result.size(), 1);

	ASSERT_EQ(loop.del(c0.get()), 0);
	ASSERT_EQ(loop.del(c1.get()), 0);

	loop.step(1us);

	ASSERT_EQ(c0.result.size(), 3);
	ASSERT_EQ(c1.result.size(), 1);

	ASSERT_EQ(loop.del(c0.get()), 0);
	ASSERT_EQ(loop.del(c1.get()), ENOENT);

	loop.step(1us);

	ASSERT_EQ(c0.result.size(), 3);
	ASSERT_EQ(c1.result.size(), 1);

	loop.add(c0.get());
	loop.add(c0.get());

	c0.reset();
}

TEST(Channel, DeferRaw)
{
	tll_channel_internal_t internal = {};
	tll_channel_internal_init(&internal);
	tll::channel::DeferFunc func;
	tll::channel::DeferSingle single;
	tll::channel::DeferTask<int> task;

	unsigned counter = 0;

	func.init(&internal);
	single.init(&internal);
	task.init(&internal, [&counter](auto v) { counter += v; return 0; });

	ASSERT_EQ(internal.dcaps, 0);
	func.defer([&counter]() { counter += 1; return 0; });
	ASSERT_EQ(internal.dcaps, tll::dcaps::Process | tll::dcaps::Pending);
	func.defer([&counter]() { counter += 2; return 0; });
	ASSERT_EQ(internal.dcaps, tll::dcaps::Process | tll::dcaps::Pending);

	ASSERT_EQ(counter, 0);
	func.process();
	ASSERT_EQ(counter, 3);
	ASSERT_EQ(internal.dcaps, 0);

	func.process();
	ASSERT_EQ(counter, 3);

	counter = 0;
	ASSERT_EQ(internal.dcaps, 0);
	task.defer(1);
	ASSERT_EQ(internal.dcaps, tll::dcaps::Process | tll::dcaps::Pending);
	task.defer(2);
	ASSERT_EQ(internal.dcaps, tll::dcaps::Process | tll::dcaps::Pending);

	ASSERT_EQ(counter, 0);
	task.process();
	ASSERT_EQ(counter, 3);
	ASSERT_EQ(internal.dcaps, 0);

	task.process();
	ASSERT_EQ(internal.dcaps, 0);

	counter = 0;
	single.defer([&counter]() { counter += 1; return 0; });
	ASSERT_EQ(internal.dcaps, tll::dcaps::Process | tll::dcaps::Pending);
	single.defer([&counter]() { counter += 2; return 0; });
	ASSERT_EQ(internal.dcaps, tll::dcaps::Process | tll::dcaps::Pending);

	ASSERT_EQ(counter, 0);
	single.process();
	ASSERT_EQ(counter, 2);
	ASSERT_EQ(internal.dcaps, 0);

	tll_channel_internal_clear(&internal);
}

TEST(Channel, CallbackDel)
{
	auto ctx = tll::channel::Context(tll::Config());
	ASSERT_EQ(ctx.reg(&Echo::impl), 0);

	auto c = ctx.channel("echo://;name=echo;dump=frame");
	ASSERT_TRUE(c);

	c->open();
	c->process();
	ASSERT_EQ(c->state(), tll::state::Active);

	unsigned data = 0, control = 0;
	auto cb0 = [](auto *, auto *, void * user) { (*static_cast<unsigned *>(user)) += 1; return 0; };
	auto cb1 = [](auto *, auto *, void * user) { (*static_cast<unsigned *>(user)) += 2; return 0; };
	c->callback_add(cb0, &data, TLL_MESSAGE_MASK_DATA);
	c->callback_add(cb0, &control, TLL_MESSAGE_MASK_CONTROL);
	c->callback_add(cb1, &data, TLL_MESSAGE_MASK_DATA);
	c->callback_add(cb1, &control, TLL_MESSAGE_MASK_CONTROL);

	ASSERT_EQ(data, 0);
	ASSERT_EQ(control, 0);

	tll_msg_t mdata = {}, mcontrol = { .type = TLL_MESSAGE_CONTROL };
	c->post(&mdata);

	ASSERT_EQ(data, 3);
	ASSERT_EQ(control, 0);

	c->post(&mcontrol);

	ASSERT_EQ(data, 3);
	ASSERT_EQ(control, 3);

	c->callback_del(cb0, &data);
	c->callback_del(cb0, &control);

	c->post(&mdata);

	ASSERT_EQ(data, 5);
	ASSERT_EQ(control, 3);

	c->post(&mcontrol);

	ASSERT_EQ(data, 5);
	ASSERT_EQ(control, 5);

	c->open();
}
