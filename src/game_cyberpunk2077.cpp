#include "game_cyberpunk2077.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <vector>

#include <Windows.h>

#include <soup/DetourHook.hpp>
#include <soup/Module.hpp>
#include <soup/Pattern.hpp>
#include <soup/SharedLibrary.hpp>

#include "common.hpp"

using namespace soup;

// Since 2.51, UserMappingAxis::OnButtonChange is inlined into its only caller, so we can no longer hook it.
// Instead, after each ContextManager::ProcessInput, we walk the axis mappings ourselves and overwrite the value of every axis button.

static DetourHook ContextManager_ProcessInput_hook;

static std::mutex keys_mtx;
static std::vector<uint16_t> keys; // keys that were seen pressed on an axis mapping
static void* last_user_mapping = nullptr;

struct AxisButton
{
	uint16_t key;
	float value;
	bool pressed;
};
static_assert(offsetof(AxisButton, value) == 4);
static_assert(offsetof(AxisButton, pressed) == 8);
static_assert(sizeof(AxisButton) == 12);

// UserMapping (ContextManager + 0x8) + 0x60 -> hash map of axis mappings.
// Layout as accessed by the 2.51 input code:
//   map  + 0x00: uint32_t* buckets (node index, 0xFFFFFFFF = none)
//   map  + 0x08: uint32_t size
//   map  + 0x0C: uint32_t bucket count
//   map  + 0x10: uint8_t* nodes
//   map  + 0x1C: uint32_t node stride
//   node + 0x00: uint32_t next node index
//   node + 0x20: AxisButton* buttons
//   node + 0x2C: uint32_t button count
template <typename F>
static void for_each_axis_button(void* user_mapping, F&& f)
{
	if (!user_mapping)
	{
		return;
	}
	auto map = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(user_mapping) + 0x60);
	if (!map || *reinterpret_cast<uint32_t*>(map + 0x08) == 0)
	{
		return;
	}
	auto buckets = *reinterpret_cast<uint32_t**>(map);
	const auto bucket_count = *reinterpret_cast<uint32_t*>(map + 0x0C);
	auto nodes = *reinterpret_cast<uint8_t**>(map + 0x10);
	const auto node_stride = *reinterpret_cast<uint32_t*>(map + 0x1C);
	if (!buckets || !nodes)
	{
		return;
	}
	for (uint32_t b = 0; b != bucket_count; ++b)
	{
		for (uint32_t i = buckets[b]; i != 0xFFFFFFFF; )
		{
			auto node = nodes + static_cast<size_t>(i) * node_stride;
			auto buttons = *reinterpret_cast<AxisButton**>(node + 0x20);
			const auto num_buttons = *reinterpret_cast<uint32_t*>(node + 0x2C);
			for (uint32_t j = 0; j != num_buttons; ++j)
			{
				f(buttons[j]);
			}
			i = *reinterpret_cast<uint32_t*>(node);
		}
	}
}

static void __fastcall ContextManager_ProcessInput_detour(void* _this, float dt, void* cache, uint64_t time)
{
	reinterpret_cast<decltype(&ContextManager_ProcessInput_detour)>(ContextManager_ProcessInput_hook.original)(_this, dt, cache, time);

	{
		std::lock_guard lock(keys_mtx);
		last_user_mapping = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(_this) + 0x8);
		for_each_axis_button(last_user_mapping, [](AxisButton& button)
		{
			const bool known = std::find(keys.begin(), keys.end(), button.key) != keys.end();
			if (!known)
			{
				if (!button.pressed)
				{
					return;
				}
				keys.emplace_back(button.key);
			}
			button.value = std::copysign(analogsense_transform_value(wooting_analog_read_analog(button.key)), button.value);
		});
	}

	analogsense_on_input_tick();
}

void cyberpunk2077_init()
{
	auto ContextManager_ProcessInput = Module(nullptr).range.scan(Pattern("48 89 5C 24 ? 48 89 6C 24 ? 56 57 41 54 41 56 41 57 48 81 EC ? ? ? ? 4C 89 89 ? ? ? ? 4C 8B F1 48 83 C1 28 0F 29 B4 24 ? ? ? ? 4D 8B F8 0F 28 F1")).as<void*>();
	std::cout << "ContextManager_ProcessInput = " << ContextManager_ProcessInput << std::endl;
	if (!ContextManager_ProcessInput)
	{
		std::cout << "Pattern scan failed, this game version is not supported." << std::endl;
		return;
	}

	ContextManager_ProcessInput_hook.detour = reinterpret_cast<void*>(&ContextManager_ProcessInput_detour);
	ContextManager_ProcessInput_hook.target = ContextManager_ProcessInput;
	ContextManager_ProcessInput_hook.create();
	ContextManager_ProcessInput_hook.enable();
}

void cyberpunk2077_deinit()
{
	if (ContextManager_ProcessInput_hook.isCreated())
	{
		ContextManager_ProcessInput_hook.disable();
		ContextManager_ProcessInput_hook.destroy();
	}

	{
		std::lock_guard lock(keys_mtx);
		for_each_axis_button(last_user_mapping, [](AxisButton& button)
		{
			if (std::find(keys.begin(), keys.end(), button.key) != keys.end())
			{
				button.value = std::copysign(1.0f, button.value);
			}
		});
	}
}
