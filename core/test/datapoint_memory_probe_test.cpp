/*
 * Copyright (c) 2026 Bernhard Haumacher
 */
// Probe of the datapoint table's memory (homecontrol #119): a datapoint keeps its value in 10 bytes
// (a string or raw value outside, in the model's block), and the names of the image's datapoints
// stay in the image's slot instead of being copied. The probe composes both with what the model did
// before (commands, reports, stale, restore, carry, the swap's kept values) and with every way the
// image service gives up its slot (a redeploy, a failed apply, a refused image, the unload): at each
// unmap no datapoint may name itself with bytes of the slot.
#include <cstring>
#include <string>
#include <vector>

#include "allocation_counter.h"
#include "doctest.h"
#include "fake_blob_store.h"
#include "hc/controller.h"
#include "hc/datapoint.h"
#include "hc/image/dynamic_specs.h"
#include "hc/image/image_service.h"
#include "hc/image/memory_image_slot.h"
#include "hc/knx/adapter.h"
#include "hc/knx/tunnel.h"
#include "hc/technology.h"
#include "image_support.h"
#include "knx_test_support.h"
#include "rules_test_support.h"
#include "test_support.h"

using hc::Datapoint;
using hc::DatapointFlags;
using hc::DatapointModel;
using hc::DatapointSpec;
using hc::DatapointStatus;
using hc::Quality;
using hc::StableNames;
using hc::Value;
using hc::ValueType;
using hc::image::ImageService;
using hc::image::MemoryImageSlot;

namespace {

constexpr uint8_t kRW = DatapointFlags::kReadable | DatapointFlags::kWritable;

/// Accepts every command (the model stores what it commands).
class Owner : public hc::Technology {
public:
	const char* name() const override { return "owner"; }
	bool command(const Datapoint&, const Value&) override { return true; }
};

hc::DateTime a_date_time() {
	hc::DateTime t;
	t.year = 2026;
	t.month = 12;
	t.day = 6;
	t.day_of_week = 7;
	t.hour = 10;
	t.minute = 17;
	t.second = 59;
	t.flags = hc::DateTime::kWorkingDay | hc::DateTime::kNoWorkingDay;
	return t;
}

std::string text_of(const Value& value) {
	char text[64];
	return value.format(text, sizeof(text));
}

} // namespace

TEST_CASE("Datapoint memory: values of every size keep their bytes through commands, reports, stale and restore") {
	hc_test::FakeClock clock;
	DatapointModel model(clock);
	Owner owner;
	const DatapointSpec specs[] = {
		{"text", ValueType::string, kRW},
		{"bytes", ValueType::raw, kRW},
		{"real", ValueType::real, kRW},
		{"stamp", ValueType::date_time, kRW},
		{"color", ValueType::color, kRW},
		{"text2", ValueType::string, kRW},
	};
	REQUIRE(model.load(specs, 6) == DatapointStatus::ok);
	for (uint16_t id = 0; id < 6; ++id) {
		REQUIRE(model.bind(id, owner) == DatapointStatus::ok);
		CHECK(model.get(id)->value().empty());
	}
	const std::string longest(Value::kMaxString, 'x'); // all 28 bytes and the NUL
	const uint8_t raw[Value::kMaxRaw] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 255};
	hc::Color color;
	color.red = 1;
	color.green = 2;
	color.blue = 3;
	color.white = 4;
	color.valid = hc::Color::kAll;
	CHECK(model.command(0, *Value::of_string(longest.c_str())) == DatapointStatus::ok);
	CHECK(model.report(owner, 1, *Value::of_raw(raw, sizeof(raw))) == DatapointStatus::ok);
	CHECK(model.command(2, Value::of_real(-1.0e300)) == DatapointStatus::ok);
	CHECK(model.report(owner, 3, Value::of_date_time(a_date_time())) == DatapointStatus::ok);
	CHECK(model.command(4, Value::of_color(color)) == DatapointStatus::ok);
	CHECK(model.command(5, *Value::of_string("")) == DatapointStatus::ok);

	CHECK(model.get(0)->value() == *Value::of_string(longest.c_str()));
	CHECK(std::strlen(model.get(0)->value().as_string()) == Value::kMaxString);
	CHECK(model.get(1)->value().length() == sizeof(raw));
	CHECK(std::memcmp(model.get(1)->value().raw(), raw, sizeof(raw)) == 0);
	CHECK(model.get(2)->value().as_real() == -1.0e300);
	CHECK(model.get(3)->value() == Value::of_date_time(a_date_time()));
	CHECK(model.get(3)->value().as_date_time().flags == a_date_time().flags);
	CHECK(model.get(4)->value() == Value::of_color(color));
	CHECK(model.get(5)->value().type() == ValueType::string);
	CHECK(model.get(5)->value().length() == 0);
	// The two strings have a place each: the second did not overwrite the first.
	CHECK(text_of(model.get(0)->value()) == "\"" + longest + "\"");

	// A shorter string leaves nothing of the longer one behind.
	CHECK(model.command(0, *Value::of_string("ab")) == DatapointStatus::ok);
	CHECK(model.get(0)->value() == *Value::of_string("ab"));
	CHECK(std::string(model.get(0)->value().as_string()) == "ab");

	// Stale keeps the value; the old value a listener sees is the stored one.
	CHECK(model.report_stale(owner, 1) == DatapointStatus::ok);
	CHECK(model.get(1)->quality() == Quality::stale);
	CHECK(std::memcmp(model.get(1)->value().raw(), raw, sizeof(raw)) == 0);

	// Restore and carry into a fresh model; carry of no value leaves none.
	DatapointModel next(clock);
	REQUIRE(next.load(specs, 6) == DatapointStatus::ok);
	CHECK(next.restore(0, *Value::of_string("restored")) == DatapointStatus::ok);
	CHECK(next.get(0)->value() == *Value::of_string("restored"));
	CHECK(next.carry(1, model.get(1)->value(), Quality::stale, 5, false) == DatapointStatus::ok);
	CHECK(next.get(1)->value() == model.get(1)->value());
	CHECK(next.carry(3, Value(), Quality::unknown, 0, false) == DatapointStatus::ok);
	CHECK(next.get(3)->value().empty());
	CHECK(next.carry(2, *Value::of_string("no"), Quality::good, 0, false) == DatapointStatus::wrong_type);
	CHECK(next.get(2)->value().empty());
}

TEST_CASE("Datapoint memory: a reload that keeps the values moves strings to their new places") {
	hc_test::FakeClock clock;
	DatapointModel model(clock);
	const DatapointSpec first[] = {
		{"a", ValueType::string, kRW},
		{"b", ValueType::boolean, kRW},
		{"c", ValueType::string, kRW},
	};
	REQUIRE(model.load(first, 3) == DatapointStatus::ok);
	REQUIRE(model.command(0, *Value::of_string("first a")) == DatapointStatus::ok);
	REQUIRE(model.command(1, Value::of_bool(true)) == DatapointStatus::ok);
	REQUIRE(model.command(2, *Value::of_string("first c")) == DatapointStatus::ok);
	// Reordered, one new string before them, `b` becomes a string (no value kept: another type).
	const DatapointSpec second[] = {
		{"new", ValueType::string, kRW},
		{"c", ValueType::string, kRW},
		{"b", ValueType::string, kRW},
		{"a", ValueType::string, kRW},
	};
	REQUIRE(model.load(second, 4, true) == DatapointStatus::ok);
	CHECK(model.find("new")->value().empty());
	CHECK(model.find("c")->value() == *Value::of_string("first c"));
	CHECK(model.find("b")->value().empty());
	CHECK(model.find("a")->value() == *Value::of_string("first a"));
	REQUIRE(model.command(model.find("b")->id(), *Value::of_string("now b")) == DatapointStatus::ok);
	CHECK(model.find("a")->value() == *Value::of_string("first a"));
	CHECK(model.find("c")->value() == *Value::of_string("first c"));
}

TEST_CASE("Datapoint memory: names inside the stable bytes stay in place, the others are copied") {
	hc_test::FakeClock clock;
	DatapointModel model(clock);
	// "alpha\0beta\0gamma" and nothing after gamma: its NUL lies outside the stable bytes.
	const char stable_bytes[] = "alpha\0beta\0gamma\0";
	StableNames stable;
	stable.begin = stable_bytes;
	stable.size = 16; // up to and with the "a" of gamma, not its NUL
	std::string outside = "delta";
	std::string gamma(stable_bytes + 11);
	REQUIRE(gamma == "gamma");
	const DatapointSpec specs[] = {
		{stable_bytes + 6, ValueType::boolean, kRW}, // beta
		{outside.c_str(), ValueType::boolean, kRW},
		{stable_bytes, ValueType::string, kRW},      // alpha
		{stable_bytes + 11, ValueType::boolean, kRW}, // gamma: its NUL is not stable
	};
	REQUIRE(model.load(specs, 4, false, stable) == DatapointStatus::ok);
	CHECK(model.get(0)->name() == stable_bytes + 6);
	CHECK(model.get(2)->name() == stable_bytes);
	CHECK(model.get(1)->name() != outside.c_str());
	CHECK(std::string(model.get(1)->name()) == "delta");
	CHECK(model.get(3)->name() != stable_bytes + 11);
	CHECK(std::string(model.get(3)->name()) == "gamma");
	for (const char* name : {"alpha", "beta", "gamma", "delta"}) {
		REQUIRE_MESSAGE(model.find(name) != nullptr, name);
		CHECK(std::string(model.find(name)->name()) == name);
	}
	outside = "changed"; // the copy is the model's own
	CHECK(model.find("delta") != nullptr);
	CHECK(model.find("changed") == nullptr);

	// What the load allocates: the names in place cost nothing.
	std::vector<std::string> names;
	std::string block;
	for (int i = 0; i < 100; ++i) {
		names.push_back("some.long.datapoint.name." + std::to_string(i));
	}
	for (const std::string& name : names) {
		block += name;
		block.push_back('\0');
	}
	std::vector<DatapointSpec> copied;
	std::vector<DatapointSpec> in_place;
	size_t at = 0;
	size_t name_bytes = 0;
	for (const std::string& name : names) {
		copied.push_back(DatapointSpec{name.c_str(), ValueType::real, kRW});
		in_place.push_back(DatapointSpec{block.c_str() + at, ValueType::real, kRW});
		at += name.size() + 1;
		name_bytes += name.size() + 1;
	}
	StableNames all;
	all.begin = block.data();
	all.size = block.size();
	size_t with_copies = 0;
	size_t without = 0;
	{
		DatapointModel m(clock);
		hc_test::AllocationScope scope;
		REQUIRE(m.load(copied.data(), copied.size()) == DatapointStatus::ok);
		with_copies = scope.live();
	}
	{
		DatapointModel m(clock);
		hc_test::AllocationScope scope;
		REQUIRE(m.load(in_place.data(), in_place.size(), false, all) == DatapointStatus::ok);
		without = scope.live();
		CHECK(m.find("some.long.datapoint.name.42") != nullptr);
	}
	CHECK(with_copies - without == name_bytes);
	CHECK(without <= 100 * sizeof(Datapoint) + 100 * sizeof(uint16_t) + 4 * sizeof(void*));
}

namespace {

/// The image slot of the device: a mapping of the flash that must not be read after unmap(). Each
/// unmap (also the one of a write or an erase) counts the model's datapoints whose name lies in it.
class CheckingSlot : public MemoryImageSlot {
public:
	void unmap() override {
		check();
		MemoryImageSlot::unmap();
	}
	void begin_write() override {
		check();
		MemoryImageSlot::begin_write();
	}
	bool erase(size_t length, const char** error) override {
		check();
		return MemoryImageSlot::erase(length, error);
	}

	/// The model's datapoints named inside the slot.
	size_t names_inside() const {
		size_t n = 0;
		const char* begin = reinterpret_cast<const char*>(const_cast<CheckingSlot*>(this)->bytes());
		for (uint16_t id = 0; model != nullptr && id < model->size(); ++id) {
			const char* name = model->get(id)->name();
			n += name >= begin && name < begin + size() ? 1 : 0;
		}
		return n;
	}

	const DatapointModel* model = nullptr;
	size_t checks = 0;
	size_t violations = 0;

private:
	void check() {
		++checks;
		violations += names_inside();
	}
};

/// A provider of one datapoint of its own (as the Zigbee adapter is); armed, it makes the next
/// apply fail after the model was loaded, by binding an image datapoint the KNX adapter then cannot
/// map (as in swap_memory_test.cpp).
class OneDevice : public hc::image::DynamicSpecProvider, public hc::Technology {
public:
	const char* provider_name() const override { return "probe"; }
	const char* name() const override { return "probe"; }
	bool command(const Datapoint&, const Value&) override { return true; }
	bool dynamic_specs(const hc::image::ImageBindings&, const hc::image::DynamicSpec*& specs, size_t& count,
		const char**) override {
		spec_.spec = DatapointSpec{name_.c_str(), ValueType::unsigned_int, kRW};
		spec_.technology = this;
		specs = &spec_;
		count = 1;
		return true;
	}
	void model_loaded(const hc::image::ImageBindings&) override {
		if (model_ == nullptr) {
			return;
		}
		const Datapoint* dp = model_->find(victim_);
		if (dp != nullptr && model_->bind(dp->id(), hijack_) == DatapointStatus::ok) {
			model_ = nullptr;
		}
	}
	void model_cleared() override {}
	void rename(const char* name) {
		name_ = name;
		notify_specs_changed();
	}
	void fail_next(DatapointModel& model, const char* victim) {
		model_ = &model;
		victim_ = victim;
	}

private:
	std::string name_ = "probe.device";
	hc::image::DynamicSpec spec_;
	DatapointModel* model_ = nullptr;
	const char* victim_ = nullptr;
	hc_test::TestTechnology hijack_;
};

struct SlotRig {
	hc_test::FakePlatform p;
	hc::Controller controller{p.platform()};
	DatapointModel model{p.clock};
	hc_test::FakeUdpSocket socket{p.clock};
	hc::knx::KnxTunnel tunnel{controller.loop(), p.clock, controller.connectivity(), socket};
	hc::knx::KnxAdapter adapter{controller.loop(), p.clock, model, tunnel};
	hc_test::FakeBlobStore blobs;
	CheckingSlot slot;
	OneDevice device;
	ImageService service{controller, model, blobs, slot, adapter, &tunnel};

	SlotRig() {
		slot.model = &model;
		controller.start();
		controller.connectivity().link_up("192.0.2.10");
		adapter.start();
		REQUIRE(service.add_provider(device));
		service.start();
	}

	void settle() {
		for (int i = 0; i < 20; ++i) {
			p.clock.now_ms += 1000;
			controller.run_once();
		}
	}
};

std::string example() {
	std::string text;
	REQUIRE(hc_test::read_text(HC_SPEC_DIR "/fixtures/images/example.json", text));
	return text;
}

} // namespace

TEST_CASE("Datapoint memory: the image's names stay in its slot, and no unmap leaves the model reading it") {
	SlotRig rig;
	std::string text = example();
	REQUIRE_MESSAGE(hc_test::deploy(rig.service, text), hc_test::describe(rig.service.report()));
	rig.settle();
	size_t image_count = rig.model.size() - rig.service.dynamic_datapoints();
	REQUIRE(image_count > 10);
	CHECK(rig.slot.names_inside() == image_count); // every image name in place, the provider's copied
	CHECK(rig.p.sink.contains(("names in place)")));
	REQUIRE(rig.model.find("probe.device") != nullptr);

	// A provider's change reloads the model from the slot: the names stay in place.
	rig.device.rename("probe.device.renamed");
	rig.settle();
	REQUIRE(rig.model.find("probe.device.renamed") != nullptr);
	CHECK(rig.slot.names_inside() == image_count);

	// A redeploy: the old model goes before the slot is written.
	size_t checks = rig.slot.checks;
	REQUIRE(hc_test::deploy(rig.service, text));
	rig.settle();
	CHECK(rig.slot.checks > checks);
	CHECK(rig.slot.violations == 0);
	CHECK(rig.slot.names_inside() == image_count);

	// An apply that fails after the model was loaded: torn down before the unmap.
	rig.device.fail_next(rig.model, "living.light");
	checks = rig.slot.checks;
	CHECK_FALSE(hc_test::deploy(rig.service, text));
	rig.settle();
	CHECK(rig.slot.checks > checks);
	CHECK(rig.slot.violations == 0);
	CHECK(rig.slot.names_inside() == 0);
	REQUIRE(rig.model.find("probe.device.renamed") != nullptr); // the provider's stay

	// A good image again, then one the checks refuse (a broken CRC), then the unload.
	REQUIRE(hc_test::deploy(rig.service, text));
	rig.settle();
	CHECK(rig.slot.names_inside() == image_count);
	std::vector<uint8_t> broken = hc_test::compiled(text);
	broken[broken.size() / 2] ^= 0x5A;
	CHECK_FALSE(hc_test::deploy_bytes(rig.service, broken));
	rig.settle();
	CHECK(rig.slot.violations == 0);
	CHECK(rig.slot.names_inside() == 0);
	REQUIRE(hc_test::deploy(rig.service, text));
	rig.settle();
	const char* error = nullptr;
	REQUIRE(rig.service.unload(&error));
	rig.settle();
	CHECK(rig.slot.violations == 0);
	CHECK(rig.slot.names_inside() == 0);
	CHECK(rig.model.find("probe.device.renamed") != nullptr);
}
