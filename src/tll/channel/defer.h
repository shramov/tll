// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: Pavel Shramov <shramov@mexmat.net>

#ifndef _TLL_CHANNEL_DEFER_H
#define _TLL_CHANNEL_DEFER_H

#include "tll/channel/impl.h"

#include <deque>

namespace tll::channel {

namespace defer {

template <typename S>
struct DeferT
{
	using Storage = S;
	Storage data;
	tll_channel_internal_t * internal = nullptr;

	template <typename ... Args>
	int init(tll_channel_internal_t *ptr, Args ... args)
	{
		internal = ptr;
		return data.init(std::forward<Args>(args)...);
	}

	int close()
	{
		data.clear();
		return 0;
	}

	template <typename ... Args>
	int process(Args... args)
	{
		auto r = data.run(std::forward<Args>(args)...);
		update_dcaps();
		return r;
	}

	template <typename Task>
	void defer(Task && f)
	{
		data.emplace_back(std::move(f));
		update_dcaps();
	}

	void update_dcaps()
	{
		auto caps = tll::dcaps::Process | tll::dcaps::Pending;
		tll_channel_internal_set_dcaps(internal, data.empty() ? 0 : caps, caps);
	}
};

struct FuncList : public std::deque<std::function<int()>>
{
	int init() { return 0; }
	int run()
	{
		while (this->size()) {
			auto f = std::move(this->front());
			this->pop_front();
			if (auto r = f(); r)
				return r;
		}
		return 0;
	}
};

struct FuncSingle
{
	std::optional<std::function<int()>> func;
	int init() { return 0; }

	void emplace_back(std::function<int()> && f) noexcept { func = std::move(f); }
	constexpr bool empty() const noexcept { return !func; }

	void clear() { func = std::nullopt; }

	int run()
	{
		if (func) {
			std::optional<std::function<int()>> f;
			std::swap(f, func);
			return (*f)();
		}
		return 0;
	}
};

template <typename Task>
struct TaskList : public std::deque<Task>
{
	std::function<int(Task)> func = nullptr;

	int init(std::function<int(Task)> && f)
	{
		func = std::move(f);
		return 0;
	}

	int run()
	{
		if (!func)
			return ENOSYS;
		while (this->size()) {
			Task t = std::move(this->front());
			this->pop_front();
			if (auto r = func(std::move(t)); r)
				return r;
		}
		return 0;
	}
};
} // namespace defer

using DeferFunc = defer::DeferT<defer::FuncList>;
using DeferSingle = defer::DeferT<defer::FuncSingle>;

template <typename Task>
using DeferTask = defer::DeferT<defer::TaskList<Task>>;

} // namespace tll::channel

#endif//_TLL_CHANNEL_DEFER_H
