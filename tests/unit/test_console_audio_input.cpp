/**
 * @file tests/unit/test_console_audio_input.cpp
 * @brief Tests for Console audio and Dashboard input through their stream entry points.
 */

#ifdef SUNSHINE_ENABLE_CONSOLE
  // test includes
  #include "../tests_common.h"

  // standard includes
  #include <bit>
  #include <chrono>
  #include <cstdint>
  #include <cstring>
  #include <deque>
  #include <future>
  #include <limits>
  #include <memory>
  #include <string>
  #include <thread>
  #include <utility>
  #include <vector>

  // lib includes
  #include <opus/opus_multistream.h>

extern "C" {
  #include <moonlight-common-c/src/Input.h>
  #include <moonlight-common-c/src/Limelight.h>
}

  // local includes
  #include "src/audio.h"
  #include "src/config.h"
  #include "src/globals.h"
  #include "src/input.h"
  #include "src/platform/linux/console.h"
  #include "src/utility.h"

namespace {
  using namespace std::chrono_literals;
  using platf::console::dashboard_action_e;

  /**
   * @brief Select Console mode and restore the shared settings after each test.
   */
  class ConsoleAudioInputTest: public testing::Test {
  protected:
    /** @brief Select Console mode and enable client audio and controller input. */
    void SetUp() override {
      capture_ = std::exchange(config::video.capture, "console");
      audio_enabled_ = std::exchange(config::audio.stream, true);
      controller_enabled_ = std::exchange(config::input.controller, true);
      input::testing::set_input_task_sink([this](auto input) {
        tasks_.push_back(std::move(input));
      });
      input::testing::set_dashboard_action_sink([this](auto action) {
        actions_.push_back(action);
      });
    }

    /** @brief Remove test callbacks and restore the original configuration. */
    void TearDown() override {
      input::testing::set_dashboard_action_sink({});
      input::testing::set_input_task_sink({});
      config::input.controller = controller_enabled_;
      config::audio.stream = audio_enabled_;
      config::video.capture = std::move(capture_);
    }

    /** @brief Drain each task through the production worker dispatch function. */
    void drain_input() {
      while (!tasks_.empty()) {
        auto input = std::move(tasks_.front());
        tasks_.pop_front();
        input::testing::process_queued_messages(std::move(input));
      }
    }

    std::deque<std::shared_ptr<input::input_t>> tasks_;  ///< Scheduled input tasks captured by the test runner.
    std::vector<dashboard_action_e> actions_;  ///< Actions recorded in dispatch order.

  private:
    std::string capture_;  ///< Original capture backend.
    bool audio_enabled_ {};  ///< Original client audio setting.
    bool controller_enabled_ {};  ///< Original controller input setting.
  };

  /** @brief Exercise the Moonlight controller route with a deterministic PS5 connection and hold timer. */
  class ConsoleControllerTest: public ConsoleAudioInputTest {
  protected:
    /** @brief Capture Remote Play input and the Dashboard focus callbacks. */
    void SetUp() override {
      ConsoleAudioInputTest::SetUp();
      input::testing::set_console_controller_hooks({
        .generation = [this] {
          return generation_;
        },
        .send = [this](auto generation, auto state) {
          sent_.emplace_back(generation, state);
        },
        .dashboard_focused = [this] {
          return focused_;
        },
        .open_dashboard = [this] {
          focused_ = true;
        },
        .schedule = [this](auto task, auto duration) {
          EXPECT_EQ(duration, 1s);
          holds_.push_back(std::move(task));
        },
        .touch = [this](auto generation, auto touch) {
          touches_.emplace_back(generation, touch);
        },
        .motion = [this](auto generation, auto motion) {
          motions_.emplace_back(generation, motion);
        },
      });
      input::testing::set_dashboard_action_sink([this](auto action) {
        actions_.push_back(action);
        if (action == dashboard_action_e::back) {
          focused_ = false;
        }
      });
    }

    /** @brief Release the test controller and restore production endpoints. */
    void TearDown() override {
      input::testing::set_console_controller_hooks({});
      ConsoleAudioInputTest::TearDown();
    }

    std::uint64_t generation_ {1};  ///< Simulated connected session token.
    std::vector<std::pair<std::uint64_t, platf::gamepad_state_t>> sent_;  ///< State submitted to the PS5.
    std::vector<std::pair<std::uint64_t, platf::gamepad_touch_t>> touches_;  ///< Touchpad events submitted to the PS5.
    std::vector<std::pair<std::uint64_t, platf::gamepad_motion_t>> motions_;  ///< Sensor samples submitted to the PS5.
    std::deque<std::function<void()>> holds_;  ///< Scheduled overlay gesture callbacks.
    bool focused_ {};  ///< Dashboard focus seen by outgoing controller packets.
  };

  /**
   * @brief Send a full Moonlight controller state through packet validation and queuing.
   *
   * @param input Stream input state.
   * @param buttons Current controller buttons.
   * @param slot Controller index within the client.
   * @param active_mask Bit mask of connected client controllers.
   * @param left_x Horizontal position of the left stick.
   * @param left_y Vertical position of the left stick.
   */
  void send_controller(std::shared_ptr<input::input_t> &input, std::uint16_t buttons, std::int16_t slot = 0, std::int16_t active_mask = 1, std::int16_t left_x = 0, std::int16_t left_y = 0) {
    NV_MULTI_CONTROLLER_PACKET packet {};
    packet.header.size = util::endian::big<std::uint32_t>(sizeof(packet) - sizeof(packet.header.size));
    packet.header.magic = util::endian::little<std::uint32_t>(MULTI_CONTROLLER_MAGIC_GEN5);
    packet.buttonFlags = util::endian::little(buttons);
    packet.controllerNumber = util::endian::little(slot);
    packet.activeGamepadMask = util::endian::little(active_mask);
    packet.leftStickX = util::endian::little(left_x);
    packet.leftStickY = util::endian::little(left_y);
    std::vector<std::uint8_t> bytes(sizeof(packet));
    std::memcpy(bytes.data(), &packet, sizeof(packet));
    input::passthrough(input, std::move(bytes));
  }

  /** @brief Send a Moonlight controller extension through the normal stream packet queue. */
  template<class Packet>
  void send_controller_extension(std::shared_ptr<input::input_t> &stream, std::uint32_t magic, Packet packet) {
    packet.header.size = util::endian::big<std::uint32_t>(sizeof(packet) - sizeof(packet.header.size));
    packet.header.magic = util::endian::little(magic);
    std::vector<std::uint8_t> bytes(sizeof(packet));
    std::memcpy(bytes.data(), &packet, sizeof(packet));
    input::passthrough(stream, std::move(bytes));
  }

  /** @brief Encode the little-endian float used by Moonlight touch and motion events. */
  void encode_float(netfloat &output, float value) {
    const auto bytes = util::endian::little(std::bit_cast<std::uint32_t>(value));
    std::memcpy(output, &bytes, sizeof(output));
  }

  /**
   * @brief Send the first controller's left-stick position.
   *
   * @param input Stream input state.
   * @param x Horizontal position.
   * @param y Vertical position.
   */
  void send_left_stick(std::shared_ptr<input::input_t> &input, std::int16_t x, std::int16_t y) {
    send_controller(input, 0, 0, 1, x, y);
  }

  /** @brief Opening the Dashboard clears held controls and waits for a full release before returning to the game. */
  TEST_F(ConsoleControllerTest, ReleasesInputAndRumbleWhenOverlayOpens) {
    auto mail = std::make_shared<safe::mail_raw_t>();
    auto stream = input::alloc(mail, "console-controller-a");
    const auto feedback = mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
    send_controller(stream, 0);
    send_controller(stream, platf::A | platf::LEFT_STICK | platf::RIGHT_STICK);
    drain_input();
    ASSERT_EQ(holds_.size(), 1);
    ASSERT_FALSE(sent_.empty());
    EXPECT_EQ(sent_.back().second.buttonFlags, platf::A);
    input::testing::deliver_console_feedback(generation_, platf::gamepad_feedback_msg_t::make_rumble(0, 1000, 2000));
    const auto vibration = feedback->pop(0ms);
    ASSERT_TRUE(vibration);
    EXPECT_EQ(vibration->data.rumble.lowfreq, 1000);

    holds_.front()();
    EXPECT_TRUE(focused_);
    EXPECT_EQ(sent_.back().second.buttonFlags, 0);
    const auto stopped = feedback->pop(0ms);
    ASSERT_TRUE(stopped);
    EXPECT_EQ(stopped->data.rumble.lowfreq, 0);
    EXPECT_EQ(stopped->data.rumble.highfreq, 0);
    input::testing::deliver_console_feedback(generation_, platf::gamepad_feedback_msg_t::make_rumble(0, 1000, 2000));
    EXPECT_FALSE(feedback->pop(0ms));

    send_controller(stream, platf::A);
    drain_input();
    EXPECT_TRUE(actions_.empty());
    send_controller(stream, 0);
    send_controller(stream, platf::B);
    drain_input();
    EXPECT_FALSE(focused_);
    const auto paused_size = sent_.size();
    send_controller(stream, platf::B);
    drain_input();
    EXPECT_EQ(sent_.size(), paused_size);
    send_controller(stream, 0);
    send_controller(stream, platf::X, 0, 1, -12000, 18000);
    drain_input();
    EXPECT_EQ(sent_.back().second.buttonFlags, platf::X);
    EXPECT_EQ(sent_.back().second.lsX, -12000);
    EXPECT_EQ(sent_.back().second.lsY, 18000);
  }

  /** @brief Route one slot and ignore held input and stale feedback after switching ownership. */
  TEST_F(ConsoleControllerTest, HandlesOwnershipAndGenerationChanges) {
    auto first_mail = std::make_shared<safe::mail_raw_t>();
    auto next_mail = std::make_shared<safe::mail_raw_t>();
    auto first = input::alloc(first_mail, "console-controller-first");
    auto next = input::alloc(next_mail, "console-controller-next");
    const auto first_feedback = first_mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
    const auto next_feedback = next_mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
    send_controller(first, 0);
    send_controller(first, platf::A);
    drain_input();
    const auto sent_before = sent_.size();
    send_controller(first, platf::Y, 1, 3);
    send_controller(next, platf::B);
    drain_input();
    EXPECT_EQ(sent_.size(), sent_before);

    input::release_console_controller();
    ASSERT_EQ(sent_.size(), sent_before + 1);
    EXPECT_EQ(sent_.back().second.buttonFlags, 0);
    ASSERT_TRUE(first_feedback->pop(0ms));
    const auto old_generation = generation_++;
    send_controller(next, platf::B);
    drain_input();
    EXPECT_EQ(sent_.size(), sent_before + 1);
    send_controller(next, 0);
    send_controller(next, platf::B);
    drain_input();
    EXPECT_EQ(sent_.back().first, generation_);
    EXPECT_EQ(sent_.back().second.buttonFlags, platf::B);
    input::testing::deliver_console_feedback(old_generation, platf::gamepad_feedback_msg_t::make_rumble(0, 1000, 1000));
    EXPECT_FALSE(next_feedback->pop(0ms));
    input::testing::deliver_console_feedback(generation_, platf::gamepad_feedback_msg_t::make_rumble(0, 2000, 2000));
    const auto vibration = next_feedback->pop(0ms);
    ASSERT_TRUE(vibration);
    EXPECT_EQ(vibration->data.rumble.lowfreq, 2000);
    EXPECT_FALSE(first_feedback->pop(0ms));

    input::reset(next);
    EXPECT_EQ(sent_.back().second.buttonFlags, 0);
    const auto stopped = next_feedback->pop(0ms);
    ASSERT_TRUE(stopped);
    EXPECT_EQ(stopped->data.rumble.lowfreq, 0);
  }

  /** @brief Releasing either stick before the hold interval prevents the Dashboard from opening. */
  TEST_F(ConsoleControllerTest, IgnoresAReleasedOverlayChord) {
    auto mail = std::make_shared<safe::mail_raw_t>();
    auto stream = input::alloc(mail, "console-controller-hold");
    send_controller(stream, 0);
    send_controller(stream, platf::LEFT_STICK | platf::RIGHT_STICK);
    send_controller(stream, platf::LEFT_STICK);
    drain_input();
    ASSERT_EQ(holds_.size(), 1);
    holds_.front()();
    EXPECT_FALSE(focused_);
    EXPECT_EQ(sent_.back().second.buttonFlags, platf::LEFT_STICK);
  }

  /** @brief Hand off down/up transitions even while a management task occupies the shared worker. */
  TEST_F(ConsoleAudioInputTest, DeliversButtonEdgesWhileTheSharedWorkerIsBusy) {
    ASSERT_FALSE(task_pool.running());
    std::promise<void> entered;
    std::promise<void> release;
    auto waiting = release.get_future();
    task_pool.start(1);
    task_pool.push([&] {
      entered.set_value();
      waiting.wait();
    });
    const auto stop_worker = util::fail_guard([&] {
      release.set_value();
      task_pool.stop();
      task_pool.join();
    });
    ASSERT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);

    input::testing::set_input_task_sink({});
    safe::queue_t<std::uint32_t> sent;
    input::testing::set_console_controller_hooks({
      .generation = [] {
        return 1;
      },
      .send = [&](auto, auto state) {
        sent.raise(state.buttonFlags);
      },
      .dashboard_focused = [] {
        return false;
      },
    });
    auto stream = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-controller-async");
    const auto reset_stream = util::fail_guard([&] {
      input::reset(stream);
      input::testing::set_console_controller_hooks({});
    });
    send_controller(stream, 0);
    send_controller(stream, platf::A);
    send_controller(stream, 0);
    send_controller(stream, platf::B);
    for (const std::uint32_t expected : std::array<std::uint32_t, 4> {0, platf::A, 0, platf::B}) {
      const auto state = sent.pop(2s);
      ASSERT_TRUE(state);
      EXPECT_EQ(*state, expected);
    }
    input::reset(stream);
    const auto neutral = sent.pop(0ms);
    ASSERT_TRUE(neutral);
    EXPECT_EQ(*neutral, 0u);
  }

  /** @brief Release held buttons on overload and require a neutral state before accepting new presses. */
  TEST_F(ConsoleControllerTest, ReleasesHeldControlsWhenTheQueueOverflows) {
    auto stream = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-controller-overflow");
    send_controller(stream, 0);
    send_controller(stream, platf::A);
    drain_input();
    ASSERT_EQ(sent_.size(), 2u);

    for (int pending = 0; pending < 257; ++pending) {
      send_controller(stream, platf::B);
    }
    send_controller(stream, platf::B);
    drain_input();
    ASSERT_EQ(sent_.size(), 3u);
    EXPECT_EQ(sent_.back().second.buttonFlags, 0u);

    send_controller(stream, 0);
    send_controller(stream, platf::X);
    drain_input();
    EXPECT_EQ(sent_.back().second.buttonFlags, platf::X);
  }

  /** @brief Drop packets that were waiting for the previous owner when its stream closes. */
  TEST_F(ConsoleControllerTest, ClearsQueuedPressesOnStreamDisconnect) {
    auto stream = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-controller-reset");
    send_controller(stream, 0);
    send_controller(stream, platf::A);
    drain_input();
    send_controller(stream, platf::B);
    send_controller(stream, 0);
    input::reset(stream);
    drain_input();
    ASSERT_EQ(sent_.size(), 3u);
    EXPECT_EQ(sent_.back().second.buttonFlags, 0u);
  }

  /** @brief Touch and sensor traffic follow the owning slot and stop when the Dashboard opens. */
  TEST_F(ConsoleControllerTest, RoutesDualSenseTouchMotionAndTriggerEffectsOnlyWhileFocused) {
    const auto mail = std::make_shared<safe::mail_raw_t>();
    auto stream = input::alloc(mail, "console-controller-dualsense");
    auto other = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-controller-other");
    const auto feedback = mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
    SS_CONTROLLER_ARRIVAL_PACKET arrival {};
    arrival.capabilities = util::endian::little<std::uint16_t>(LI_CCAP_TOUCHPAD | LI_CCAP_ACCEL | LI_CCAP_GYRO);
    send_controller_extension(stream, SS_CONTROLLER_ARRIVAL_MAGIC, arrival);
    send_controller_extension(other, SS_CONTROLLER_ARRIVAL_MAGIC, arrival);
    send_controller(stream, 0);
    drain_input();

    for (const auto type : {LI_MOTION_TYPE_ACCEL, LI_MOTION_TYPE_GYRO}) {
      const auto request = feedback->pop(0ms);
      ASSERT_TRUE(request);
      EXPECT_EQ(request->type, platf::gamepad_feedback_e::set_motion_event_state);
      EXPECT_EQ(request->id, 0);
      EXPECT_EQ(request->data.motion_event_state.motion_type, type);
      EXPECT_EQ(request->data.motion_event_state.report_rate, 100);
    }

    SS_CONTROLLER_TOUCH_PACKET touch {};
    touch.eventType = LI_TOUCH_EVENT_DOWN;
    touch.pointerId = util::endian::little<std::uint32_t>(456);
    encode_float(touch.x, 0.25f);
    encode_float(touch.y, 0.75f);
    send_controller_extension(stream, SS_CONTROLLER_TOUCH_MAGIC, touch);
    send_controller_extension(other, SS_CONTROLLER_TOUCH_MAGIC, touch);
    touch.touchpadIndex = 1;
    send_controller_extension(stream, SS_CONTROLLER_TOUCH_MAGIC, touch);
    touch.touchpadIndex = 0;

    SS_CONTROLLER_MOTION_PACKET motion {};
    motion.motionType = LI_MOTION_TYPE_GYRO;
    encode_float(motion.y, 180.0f);
    send_controller_extension(stream, SS_CONTROLLER_MOTION_MAGIC, motion);
    send_controller_extension(other, SS_CONTROLLER_MOTION_MAGIC, motion);
    encode_float(motion.z, std::numeric_limits<float>::infinity());
    send_controller_extension(stream, SS_CONTROLLER_MOTION_MAGIC, motion);
    encode_float(motion.z, 0.0f);

    send_controller(stream, platf::LEFT_STICK | platf::RIGHT_STICK);
    drain_input();
    ASSERT_EQ(touches_.size(), 1);
    EXPECT_EQ(touches_.front().first, generation_);
    EXPECT_EQ(touches_.front().second.pointerId, 456);
    EXPECT_FLOAT_EQ(touches_.front().second.y, 0.75f);
    ASSERT_EQ(motions_.size(), 1);
    EXPECT_EQ(motions_.front().first, generation_);
    EXPECT_FLOAT_EQ(motions_.front().second.y, 180.0f);

    const std::array<std::uint8_t, 10> bytes {1, 2, 3};
    input::testing::deliver_console_feedback(generation_, platf::gamepad_feedback_msg_t::make_adaptive_triggers(0, 12, 0x21, 0x25, bytes, {}));
    const auto effects = feedback->pop(0ms);
    ASSERT_TRUE(effects);
    EXPECT_EQ(effects->data.adaptive_triggers.type_left, 0x21);
    EXPECT_EQ(effects->data.adaptive_triggers.left, bytes);

    ASSERT_EQ(holds_.size(), 1);
    holds_.front()();
    for (const auto type : {LI_MOTION_TYPE_ACCEL, LI_MOTION_TYPE_GYRO}) {
      const auto request = feedback->pop(0ms);
      ASSERT_TRUE(request);
      EXPECT_EQ(request->type, platf::gamepad_feedback_e::set_motion_event_state);
      EXPECT_EQ(request->data.motion_event_state.motion_type, type);
      EXPECT_EQ(request->data.motion_event_state.report_rate, 0);
    }
    const auto rumble_off = feedback->pop(0ms);
    ASSERT_TRUE(rumble_off);
    EXPECT_EQ(rumble_off->type, platf::gamepad_feedback_e::rumble);
    const auto effects_off = feedback->pop(0ms);
    ASSERT_TRUE(effects_off);
    EXPECT_EQ(effects_off->type, platf::gamepad_feedback_e::set_adaptive_triggers);
    EXPECT_EQ(effects_off->data.adaptive_triggers.type_left, 0x05);
    EXPECT_EQ(effects_off->data.adaptive_triggers.type_right, 0x05);
    send_controller_extension(stream, SS_CONTROLLER_TOUCH_MAGIC, touch);
    send_controller_extension(stream, SS_CONTROLLER_MOTION_MAGIC, motion);
    drain_input();
    EXPECT_EQ(touches_.size(), 1);
    EXPECT_EQ(motions_.size(), 1);
  }

  TEST_F(ConsoleAudioInputTest, RoutesOnlyNewPressesFromFirstController) {
    EXPECT_EQ(input::init(), nullptr);
    EXPECT_FALSE(input::probe_gamepads());
    EXPECT_EQ(platf::get_capabilities(), platf::platform_caps::controller_touch);

    auto input = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-client");
    send_controller(input, platf::DPAD_UP, 1, 3);
    send_controller(input, platf::DPAD_UP | platf::DPAD_LEFT);
    send_controller(input, platf::DPAD_UP | platf::DPAD_LEFT);
    send_controller(input, 0);
    send_controller(input, platf::DPAD_DOWN | platf::DPAD_RIGHT);
    send_controller(input, platf::A);
    send_controller(input, platf::B);
    send_controller(input, platf::X);
    ASSERT_EQ(tasks_.size(), 1u);
    drain_input();

    const std::vector expected {
      dashboard_action_e::up,
      dashboard_action_e::left,
      dashboard_action_e::down,
      dashboard_action_e::right,
      dashboard_action_e::confirm,
      dashboard_action_e::back,
    };
    EXPECT_EQ(actions_, expected);
    EXPECT_EQ(input::testing::gamepad_id(input, 0), -1);
  }

  TEST_F(ConsoleAudioInputTest, ClearsButtonsOnControllerRemovalAndStreamDisconnect) {
    auto input = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-client");
    send_controller(input, platf::A);
    send_controller(input, 0, 0, 0);
    send_controller(input, platf::A);
    drain_input();

    send_controller(input, platf::B);
    input::reset(input);
    send_controller(input, platf::DPAD_UP);
    drain_input();

    auto resumed = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-client");
    EXPECT_NE(input, resumed);
    send_controller(resumed, platf::A);
    drain_input();
    EXPECT_EQ(actions_, std::vector(3, dashboard_action_e::confirm));
  }

  TEST_F(ConsoleAudioInputTest, NavigatesOncePerStickDeflectionWithCenterHysteresis) {
    auto input = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-client");
    send_controller(input, 0, 1, 3, 0, 30000);
    send_left_stick(input, 16383, 16383);
    send_controller(input, platf::DPAD_RIGHT, 0, 1, 25000, 17000);
    send_left_stick(input, 25000, 17000);
    send_left_stick(input, 8192, 8193);
    send_left_stick(input, -25000, 0);
    send_left_stick(input, 8192, 8192);
    send_left_stick(input, -32768, 10000);
    send_left_stick(input, 0, 0);
    send_left_stick(input, 10000, 16384);
    send_left_stick(input, 0, 0);
    send_left_stick(input, 16384, -16384);
    drain_input();

    const std::vector expected {
      dashboard_action_e::right,
      dashboard_action_e::left,
      dashboard_action_e::up,
      dashboard_action_e::down,
    };
    EXPECT_EQ(actions_, expected);
  }

  TEST_F(ConsoleAudioInputTest, RearmsTheStickOnControllerRemovalAndStreamDisconnect) {
    auto input = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-client");
    send_left_stick(input, 0, 25000);
    send_controller(input, 0, 0, 0, 0, 25000);
    send_left_stick(input, 0, 25000);
    drain_input();

    send_left_stick(input, 0, 0);
    send_left_stick(input, -25000, 0);
    input::reset(input);
    send_left_stick(input, 0, -25000);
    drain_input();

    auto resumed = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-client");
    send_left_stick(resumed, 0, 25000);
    drain_input();
    EXPECT_EQ(actions_, std::vector(3, dashboard_action_e::up));
  }

  TEST_F(ConsoleAudioInputTest, DisabledControllerSettingSkipsDashboardDispatch) {
    config::input.controller = false;
    auto input = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-client");
    send_controller(input, platf::A);
    EXPECT_TRUE(tasks_.empty());
    EXPECT_TRUE(actions_.empty());
  }

  TEST_F(ConsoleAudioInputTest, KeyboardPacketsStayOutsideTheDashboardQueue) {
    auto input = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-client");
    NV_KEYBOARD_PACKET packet {};
    packet.header.size = util::endian::big<std::uint32_t>(sizeof(packet) - sizeof(packet.header.size));
    packet.header.magic = util::endian::little<std::uint32_t>(KEY_DOWN_EVENT_MAGIC);
    std::vector<std::uint8_t> bytes(sizeof(packet));
    std::memcpy(bytes.data(), &packet, sizeof(packet));
    input::passthrough(input, std::move(bytes));
    EXPECT_TRUE(tasks_.empty());
  }

  TEST_F(ConsoleAudioInputTest, YieldsAfterABoundedBatch) {
    auto input = input::alloc(std::make_shared<safe::mail_raw_t>(), "console-client");
    for (int press = 0; press < 33; ++press) {
      send_controller(input, platf::A);
      send_controller(input, 0);
    }
    ASSERT_EQ(tasks_.size(), 1u);
    auto first_task = std::move(tasks_.front());
    tasks_.pop_front();
    input::testing::process_queued_messages(std::move(first_task));
    ASSERT_EQ(tasks_.size(), 1u);
    EXPECT_EQ(actions_.size(), 16u);
    drain_input();
    EXPECT_EQ(actions_, std::vector(33, dashboard_action_e::confirm));
  }

  TEST_F(ConsoleAudioInputTest, EncodesSilenceForTheNegotiatedLayoutAndPacketDuration) {
    for (const auto &[mode, duration] : {std::pair {audio::STEREO, 10}, std::pair {audio::SURROUND51, 5}}) {
      const auto &layout = audio::stream_configs[mode];
      audio::config_t config {};
      config.channels = layout.channelCount;
      config.packetDuration = duration;

      auto mail = std::make_shared<safe::mail_raw_t>();
      auto shutdown = mail->event<bool>(mail::shutdown);
      auto packets = mail::man->queue<audio::packet_t>(mail::audio_packets);
      int tag = 0;
      const auto started = std::chrono::steady_clock::now();
      std::jthread capture {audio::capture, mail, config, &tag};
      auto stop_capture = util::fail_guard([&] {
        shutdown->raise(true);
      });

      int error = OPUS_OK;
      util::safe_ptr<OpusMSDecoder, opus_multistream_decoder_destroy> decoder {opus_multistream_decoder_create(
        layout.sampleRate,
        layout.channelCount,
        layout.streams,
        layout.coupledStreams,
        layout.mapping,
        &error
      )};
      ASSERT_EQ(error, OPUS_OK);
      ASSERT_TRUE(decoder);
      const int expected_samples = layout.sampleRate / 1000 * duration;
      std::vector<float> pcm(expected_samples * layout.channelCount);
      for (int index = 0; index < 3; ++index) {
        auto packet = packets->pop(2s);
        ASSERT_TRUE(packet);
        EXPECT_EQ(packet->first, &tag);
        ASSERT_EQ(opus_multistream_decode_float(decoder.get(), packet->second.begin(), static_cast<opus_int32>(packet->second.size()), pcm.data(), expected_samples, 0), expected_samples);
        for (const auto sample : pcm) {
          EXPECT_NEAR(sample, 0.0f, 0.0001f);
        }
      }
      EXPECT_GE(std::chrono::steady_clock::now() - started, std::chrono::milliseconds {2 * duration});
    }
  }

  TEST_F(ConsoleAudioInputTest, SkipsPlatformAudioAndWaitsForShutdownWithAnUnsupportedPeriod) {
    auto audio_device = audio::get_audio_ctx_ref();
    ASSERT_TRUE(audio_device);
    EXPECT_FALSE(audio_device->control);

    audio::config_t config {};
    config.channels = 2;
    config.packetDuration = 1;
    auto mail = std::make_shared<safe::mail_raw_t>();
    auto shutdown = mail->event<bool>(mail::shutdown);
    auto packets = mail::man->queue<audio::packet_t>(mail::audio_packets);
    std::jthread capture {audio::capture, mail, config, nullptr};
    auto stop_capture = util::fail_guard([&] {
      shutdown->raise(true);
    });
    EXPECT_FALSE(packets->pop(30ms));
  }
}  // namespace
#endif
