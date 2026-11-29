// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/feedbacksender.h>
#include <chiaki/time.h>

#include <string.h>

#define FEEDBACK_STATE_TIMEOUT_MIN_MS 8 // minimum time to wait between sending 2 packets
#define FEEDBACK_STATE_TIMEOUT_MAX_MS 200 // maximum time to wait between sending 2 packets

#define FEEDBACK_HISTORY_BUFFER_SIZE 0x10
// Number of most recent events repeated in every history packet.
// Analog L2/R2 produce one event per value change, so with only 4 a button release
// (e.g. L1/R1) could drop out of the window within one or two packets.
#define FEEDBACK_HISTORY_RESEND_EVENT_COUNT 0x8

// Every history event takes the next sequence number and a packet carries the number of its
// newest event. The console keeps the last number it applied and takes only as many of a
// packet's events as the number moved, so it applies each event once and a repeat of a packet
// it already has changes nothing.
//
// History packets are sent once over UDP without acknowledgement. If the packet carrying
// the last change (typically a button release) is lost and nothing else changes afterwards,
// the console never sees it and the button stays held. So after the newest history packet,
// if nothing new is queued, the same packet is sent again with the same sequence number at
// these offsets (ms after it was sent).
static const uint64_t feedback_history_tail_ms[] = { 20, 50, 100, 200 };
#define FEEDBACK_HISTORY_TAIL_COUNT (sizeof(feedback_history_tail_ms) / sizeof(feedback_history_tail_ms[0]))

static void *feedback_sender_thread_func(void *user);
static void feedback_sender_send_state(ChiakiFeedbackSender *feedback_sender, uint8_t controller_id, const ChiakiControllerState *state);
static void feedback_sender_send_history_packet(ChiakiFeedbackSender *feedback_sender, ChiakiSeqNum16 seq_num, uint8_t event_count, const uint8_t *buf, size_t buf_size);
static void feedback_sender_flush_history_locked(ChiakiFeedbackSender *feedback_sender);
static void feedback_sender_push_history_event(ChiakiFeedbackSender *feedback_sender, ChiakiFeedbackHistoryEvent *event);
static void feedback_sender_record_history(ChiakiFeedbackSender *feedback_sender, uint8_t controller_id, const ChiakiControllerState *state_prev, const ChiakiControllerState *state_now);

CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_init(ChiakiFeedbackSender *feedback_sender, ChiakiTakion *takion)
{
	feedback_sender->log = takion->log;
	feedback_sender->takion = takion;

	for(uint8_t i = 0; i < CHIAKI_FEEDBACK_PAD_COUNT; i++)
	{
		chiaki_controller_state_set_idle(&feedback_sender->controller_state_prev[i]);
		chiaki_controller_state_set_idle(&feedback_sender->controller_state_history_prev[i]);
		chiaki_controller_state_set_idle(&feedback_sender->controller_state[i]);
		feedback_sender->controller_state_changed[i] = false;
	}
	feedback_sender->active_pad_mask = 0x01;

	feedback_sender->state_seq_num = 0;

	feedback_sender->history_seq_num = 0;
	feedback_sender->history_packet_begin = 0;
	feedback_sender->history_packet_len = 0;
	feedback_sender->should_stop = false;
	feedback_sender->history_dirty = false;
	feedback_sender->history_last_size = 0;
	feedback_sender->history_last_event_count = 0;
	feedback_sender->history_last_seq_num = 0;
	feedback_sender->history_last_sent_ms = 0;
	feedback_sender->history_tail_resends = FEEDBACK_HISTORY_TAIL_COUNT;
	ChiakiErrorCode err = chiaki_feedback_history_buffer_init(&feedback_sender->history_buf, FEEDBACK_HISTORY_BUFFER_SIZE);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;

	err = chiaki_mutex_init(&feedback_sender->state_mutex, false);
	if(err != CHIAKI_ERR_SUCCESS)
		goto error_history_buffer;

	err = chiaki_cond_init(&feedback_sender->state_cond);
	if(err != CHIAKI_ERR_SUCCESS)
		goto error_mutex;

	err = chiaki_thread_create(&feedback_sender->thread, feedback_sender_thread_func, feedback_sender);
	if(err != CHIAKI_ERR_SUCCESS)
		goto error_cond;

	chiaki_thread_set_name(&feedback_sender->thread, "Chiaki Feedback Sender");

	return CHIAKI_ERR_SUCCESS;
error_cond:
	chiaki_cond_fini(&feedback_sender->state_cond);
error_mutex:
	chiaki_mutex_fini(&feedback_sender->state_mutex);
error_history_buffer:
	chiaki_feedback_history_buffer_fini(&feedback_sender->history_buf);
	return err;
}

CHIAKI_EXPORT void chiaki_feedback_sender_fini(ChiakiFeedbackSender *feedback_sender)
{
	chiaki_mutex_lock(&feedback_sender->state_mutex);
	feedback_sender->should_stop = true;
	chiaki_mutex_unlock(&feedback_sender->state_mutex);
	chiaki_cond_signal(&feedback_sender->state_cond);
	chiaki_thread_join(&feedback_sender->thread, NULL);
	chiaki_cond_fini(&feedback_sender->state_cond);
	chiaki_mutex_fini(&feedback_sender->state_mutex);
	chiaki_feedback_history_buffer_fini(&feedback_sender->history_buf);
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_set_controller_state(ChiakiFeedbackSender *feedback_sender, ChiakiControllerState *state)
{
	return chiaki_feedback_sender_set_controller_state_for_pad(feedback_sender, 0, state);
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_set_controller_state_for_pad(ChiakiFeedbackSender *feedback_sender, uint8_t controller_id, ChiakiControllerState *state)
{
	if(controller_id >= CHIAKI_FEEDBACK_PAD_COUNT)
		return CHIAKI_ERR_INVALID_DATA;
	ChiakiErrorCode err = chiaki_mutex_lock(&feedback_sender->state_mutex);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;

	if(chiaki_controller_state_equals(&feedback_sender->controller_state[controller_id], state))
	{
		chiaki_mutex_unlock(&feedback_sender->state_mutex);
		return CHIAKI_ERR_SUCCESS;
	}

	feedback_sender->controller_state[controller_id] = *state;
	if(feedback_sender->active_pad_mask & (1U << controller_id))
	{
		feedback_sender_record_history(feedback_sender, controller_id,
				&feedback_sender->controller_state_history_prev[controller_id],
				&feedback_sender->controller_state[controller_id]);
		feedback_sender_flush_history_locked(feedback_sender);
		feedback_sender->controller_state_history_prev[controller_id] = feedback_sender->controller_state[controller_id];
		feedback_sender->controller_state_changed[controller_id] = true;
	}

	chiaki_mutex_unlock(&feedback_sender->state_mutex);
	chiaki_cond_signal(&feedback_sender->state_cond);

	return CHIAKI_ERR_SUCCESS;
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_set_pad_active(ChiakiFeedbackSender *feedback_sender, uint8_t controller_id, bool active)
{
	if(controller_id == 0 || controller_id >= CHIAKI_FEEDBACK_PAD_COUNT)
		return CHIAKI_ERR_INVALID_DATA;
	ChiakiErrorCode err = chiaki_mutex_lock(&feedback_sender->state_mutex);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;
	uint8_t bit = (uint8_t)(1U << controller_id);
	bool was_active = (feedback_sender->active_pad_mask & bit) != 0;
	if(active && !was_active)
	{
		ChiakiControllerState idle;
		chiaki_controller_state_set_idle(&idle);
		feedback_sender->active_pad_mask |= bit;
		if(feedback_sender->takion->cloud_direct)
		{
			feedback_sender_flush_history_locked(feedback_sender);
			ChiakiFeedbackHistoryEvent presence_event;
			chiaki_feedback_history_event_set_presence(&presence_event, controller_id, true);
			feedback_sender_push_history_event(feedback_sender, &presence_event);
			feedback_sender_flush_history_locked(feedback_sender);
		}
		feedback_sender_record_history(feedback_sender, controller_id, &idle, &feedback_sender->controller_state[controller_id]);
		feedback_sender_flush_history_locked(feedback_sender);
		feedback_sender->controller_state_history_prev[controller_id] = feedback_sender->controller_state[controller_id];
		feedback_sender->controller_state_changed[controller_id] = true;
	}
	else if(!active && was_active)
	{
		if(feedback_sender->takion->cloud_direct)
		{
			feedback_sender_flush_history_locked(feedback_sender);
			ChiakiFeedbackHistoryEvent presence_event;
			chiaki_feedback_history_event_set_presence(&presence_event, controller_id, false);
			feedback_sender_push_history_event(feedback_sender, &presence_event);
			feedback_sender_flush_history_locked(feedback_sender);
		}
		feedback_sender->active_pad_mask &= (uint8_t)~bit;
		chiaki_controller_state_set_idle(&feedback_sender->controller_state_prev[controller_id]);
		chiaki_controller_state_set_idle(&feedback_sender->controller_state_history_prev[controller_id]);
		feedback_sender->controller_state_changed[controller_id] = false;
	}
	chiaki_mutex_unlock(&feedback_sender->state_mutex);
	if(active != was_active)
		chiaki_cond_signal(&feedback_sender->state_cond);
	return CHIAKI_ERR_SUCCESS;
}

static bool controller_state_equals_for_feedback_state(ChiakiControllerState *a, ChiakiControllerState *b)
{
	if(!(a->left_x == b->left_x
		&& a->left_y == b->left_y
		&& a->right_x == b->right_x
		&& a->right_y == b->right_y))
		return false;
#define CHECKF(n) if(a->n < b->n - 0.0000001f || a->n > b->n + 0.0000001f) return false
	CHECKF(gyro_x);
	CHECKF(gyro_y);
	CHECKF(gyro_z);
	CHECKF(accel_x);
	CHECKF(accel_y);
	CHECKF(accel_z);
	CHECKF(orient_x);
	CHECKF(orient_y);
	CHECKF(orient_z);
	CHECKF(orient_w);
#undef CHECKF
	return true;
}

static void feedback_sender_send_state(ChiakiFeedbackSender *feedback_sender, uint8_t controller_id, const ChiakiControllerState *state)
{
	ChiakiFeedbackState feedback_state;
	feedback_state.left_x = state->left_x;
	feedback_state.left_y = state->left_y;
	feedback_state.right_x = state->right_x;
	feedback_state.right_y = state->right_y;
	feedback_state.gyro_x = state->gyro_x;
	feedback_state.gyro_y = state->gyro_y;
	feedback_state.gyro_z = state->gyro_z;
	feedback_state.accel_x = state->accel_x;
	feedback_state.accel_y = state->accel_y;
	feedback_state.accel_z = state->accel_z;

	feedback_state.orient_x = state->orient_x;
	feedback_state.orient_y = state->orient_y;
	feedback_state.orient_z = state->orient_z;
	feedback_state.orient_w = state->orient_w;

	ChiakiErrorCode err = chiaki_takion_send_feedback_state_for_pad(feedback_sender->takion, feedback_sender->state_seq_num++, &feedback_state, controller_id);
	if(err != CHIAKI_ERR_SUCCESS)
		CHIAKI_LOGE(feedback_sender->log, "FeedbackSender failed to send Feedback State");
}

static void feedback_sender_send_history_packet(ChiakiFeedbackSender *feedback_sender, ChiakiSeqNum16 seq_num, uint8_t event_count, const uint8_t *buf, size_t buf_size)
{
	//CHIAKI_LOGD(feedback_sender->log, "Feedback History:");
	//chiaki_log_hexdump(feedback_sender->log, CHIAKI_LOG_DEBUG, buf, buf_size);
	chiaki_takion_send_feedback_history_with_event_count(feedback_sender->takion, seq_num, (uint8_t *)buf, buf_size, event_count);
}

static void feedback_sender_push_history_event(ChiakiFeedbackSender *feedback_sender, ChiakiFeedbackHistoryEvent *event)
{
	chiaki_feedback_history_buffer_push(&feedback_sender->history_buf, event);
	feedback_sender->history_seq_num++;
	feedback_sender->history_dirty = true;
}

static void feedback_sender_flush_history_locked(ChiakiFeedbackSender *feedback_sender)
{
	if(!feedback_sender->history_dirty)
		return;

	size_t packet_index = (feedback_sender->history_packet_begin + feedback_sender->history_packet_len)
		% CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE;
	size_t packet_size = CHIAKI_FEEDBACK_HISTORY_PACKET_BUF_SIZE;
	ChiakiErrorCode err = chiaki_feedback_history_buffer_format(
			&feedback_sender->history_buf,
			feedback_sender->history_packets[packet_index],
			&packet_size);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGE(feedback_sender->log, "Feedback Sender failed to format history buffer");
		return;
	}
	uint8_t event_count = (uint8_t)feedback_sender->history_buf.len;
	// The newest event in the packet took the number before the next one.
	ChiakiSeqNum16 seq_num = (ChiakiSeqNum16)(feedback_sender->history_seq_num - 1);

	if(feedback_sender->history_packet_len < CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE)
	{
		feedback_sender->history_packet_sizes[packet_index] = packet_size;
		feedback_sender->history_packet_event_counts[packet_index] = event_count;
		feedback_sender->history_packet_seq_nums[packet_index] = seq_num;
		feedback_sender->history_packet_len++;
	}
	else
	{
		// dropping the oldest queued packet keeps the numbering: the next packet's number still
		// moves by every event since the last packet sent
		feedback_sender->history_packet_sizes[feedback_sender->history_packet_begin] = packet_size;
		feedback_sender->history_packet_event_counts[feedback_sender->history_packet_begin] = event_count;
		feedback_sender->history_packet_seq_nums[feedback_sender->history_packet_begin] = seq_num;
		memcpy(
			feedback_sender->history_packets[feedback_sender->history_packet_begin],
			feedback_sender->history_packets[packet_index],
			packet_size);
		feedback_sender->history_packet_begin = (feedback_sender->history_packet_begin + 1)
			% CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE;
		CHIAKI_LOGW(feedback_sender->log, "Feedback Sender history packet queue overflow");
	}

	if(feedback_sender->history_buf.len > FEEDBACK_HISTORY_RESEND_EVENT_COUNT)
		feedback_sender->history_buf.len = FEEDBACK_HISTORY_RESEND_EVENT_COUNT;
	feedback_sender->history_dirty = false;

	if(feedback_sender->takion->cloud_direct)
	{
		feedback_sender->history_buf.begin = 0;
		feedback_sender->history_buf.len = 0;
	}
}

static void feedback_sender_record_history(ChiakiFeedbackSender *feedback_sender, uint8_t controller_id, const ChiakiControllerState *state_prev, const ChiakiControllerState *state_now)
{
	for(size_t i=0; i<CHIAKI_CONTROLLER_TOUCHES_MAX; i++)
	{
		if(state_prev->touches[i].id != state_now->touches[i].id && state_prev->touches[i].id >= 0)
		{
			ChiakiFeedbackHistoryEvent event;
			chiaki_feedback_history_event_set_touchpad(&event, false, (uint8_t)state_prev->touches[i].id,
					state_prev->touches[i].x, state_prev->touches[i].y);
			event.buf[0] |= controller_id;
			feedback_sender_push_history_event(feedback_sender, &event);
		}
		else if(state_now->touches[i].id >= 0
				&& (state_prev->touches[i].id != state_now->touches[i].id
					|| state_prev->touches[i].x != state_now->touches[i].x
					|| state_prev->touches[i].y != state_now->touches[i].y))
		{
			ChiakiFeedbackHistoryEvent event;
			chiaki_feedback_history_event_set_touchpad(&event, true, (uint8_t)state_now->touches[i].id,
					state_now->touches[i].x, state_now->touches[i].y);
			event.buf[0] |= controller_id;
			feedback_sender_push_history_event(feedback_sender, &event);
		}
	}

	uint64_t buttons_prev = state_prev->buttons;
	uint64_t buttons_now = state_now->buttons;
	for(uint8_t i=0; i<CHIAKI_CONTROLLER_BUTTONS_COUNT; i++)
	{
		uint64_t button_id = 1 << i;
		bool prev = buttons_prev & button_id;
		bool now = buttons_now & button_id;
		if(prev != now)
		{
			ChiakiFeedbackHistoryEvent event;
			ChiakiErrorCode err = chiaki_feedback_history_event_set_button(&event, button_id, now ? 0xff : 0);
			if(err != CHIAKI_ERR_SUCCESS)
			{
				CHIAKI_LOGE(feedback_sender->log, "Feedback Sender failed to format button history event for button id %llu", (unsigned long long)button_id);
				continue;
			}
			event.buf[0] |= controller_id;
			feedback_sender_push_history_event(feedback_sender, &event);
		}
	}

	if(state_prev->l2_state != state_now->l2_state)
	{
		ChiakiFeedbackHistoryEvent event;
		ChiakiErrorCode err = chiaki_feedback_history_event_set_button(&event, CHIAKI_CONTROLLER_ANALOG_BUTTON_L2, state_now->l2_state);
		if(err == CHIAKI_ERR_SUCCESS)
		{
			event.buf[0] |= controller_id;
			feedback_sender_push_history_event(feedback_sender, &event);
		}
		else
			CHIAKI_LOGE(feedback_sender->log, "Feedback Sender failed to format button history event for L2");
	}

	if(state_prev->r2_state != state_now->r2_state)
	{
		ChiakiFeedbackHistoryEvent event;
		ChiakiErrorCode err = chiaki_feedback_history_event_set_button(&event, CHIAKI_CONTROLLER_ANALOG_BUTTON_R2, state_now->r2_state);
		if(err == CHIAKI_ERR_SUCCESS)
		{
			event.buf[0] |= controller_id;
			feedback_sender_push_history_event(feedback_sender, &event);
		}
		else
			CHIAKI_LOGE(feedback_sender->log, "Feedback Sender failed to format button history event for R2");
	}
}

static bool state_cond_check(void *user)
{
	ChiakiFeedbackSender *feedback_sender = user;
	if(feedback_sender->should_stop || feedback_sender->history_packet_len > 0)
		return true;
	for(uint8_t i = 0; i < CHIAKI_FEEDBACK_PAD_COUNT; i++)
		if(feedback_sender->controller_state_changed[i])
			return true;
	return false;
}

static void *feedback_sender_thread_func(void *user)
{
	ChiakiFeedbackSender *feedback_sender = user;
	chiaki_thread_set_affinity(CHIAKI_THREAD_NAME_FEEDBACK);

	ChiakiErrorCode err = chiaki_mutex_lock(&feedback_sender->state_mutex);
	if(err != CHIAKI_ERR_SUCCESS)
		return NULL;

	uint64_t last_feedback_state_ms = chiaki_time_now_monotonic_ms();
	while(true)
	{
		if(feedback_sender->history_packet_len == 0)
		{
			uint64_t now_ms = chiaki_time_now_monotonic_ms();
			uint64_t next_timeout = FEEDBACK_STATE_TIMEOUT_MAX_MS;
			if(now_ms - last_feedback_state_ms < FEEDBACK_STATE_TIMEOUT_MAX_MS)
				next_timeout = FEEDBACK_STATE_TIMEOUT_MAX_MS - (now_ms - last_feedback_state_ms);
			// wake up in time for the next tail resend of the last history packet
			if(feedback_sender->history_tail_resends < FEEDBACK_HISTORY_TAIL_COUNT)
			{
				uint64_t due_ms = feedback_sender->history_last_sent_ms + feedback_history_tail_ms[feedback_sender->history_tail_resends];
				uint64_t until_due = due_ms > now_ms ? due_ms - now_ms : 0;
				if(until_due < next_timeout)
					next_timeout = until_due;
			}

			err = chiaki_cond_timedwait_pred(&feedback_sender->state_cond, &feedback_sender->state_mutex, next_timeout, state_cond_check, feedback_sender);
			if(err != CHIAKI_ERR_SUCCESS && err != CHIAKI_ERR_TIMEOUT)
				break;
		}
		else
		{
			err = CHIAKI_ERR_SUCCESS;
		}

		if(feedback_sender->should_stop)
			break;

		uint64_t now_ms = chiaki_time_now_monotonic_ms();
		bool state_timeout = now_ms - last_feedback_state_ms >= FEEDBACK_STATE_TIMEOUT_MAX_MS;
		ChiakiControllerState states_now[CHIAKI_FEEDBACK_PAD_COUNT];
		uint8_t send_state_mask = state_timeout ? feedback_sender->active_pad_mask : 0;
		bool send_feedback_history = false;
		uint8_t history_buf[CHIAKI_FEEDBACK_HISTORY_PACKET_BUF_SIZE];
		size_t history_buf_size = 0;
		uint8_t history_event_count = 0;
		ChiakiSeqNum16 history_packet_seq_num = 0;

		for(uint8_t i = 0; i < CHIAKI_FEEDBACK_PAD_COUNT; i++)
		{
			states_now[i] = feedback_sender->controller_state[i];
			if(!feedback_sender->controller_state_changed[i])
				continue;
			feedback_sender->controller_state_changed[i] = false;
			if(!(feedback_sender->active_pad_mask & (1U << i)))
				continue;
			if(feedback_sender->takion->cloud_direct
				|| !controller_state_equals_for_feedback_state(&states_now[i], &feedback_sender->controller_state_prev[i]))
				send_state_mask |= (uint8_t)(1U << i);
		}

		if(feedback_sender->history_packet_len > 0)
		{
			size_t packet_index = feedback_sender->history_packet_begin;
			history_buf_size = feedback_sender->history_packet_sizes[packet_index];
			history_event_count = feedback_sender->history_packet_event_counts[packet_index];
			history_packet_seq_num = feedback_sender->history_packet_seq_nums[packet_index];
			memcpy(history_buf, feedback_sender->history_packets[packet_index], history_buf_size);
			feedback_sender->history_packet_begin = (feedback_sender->history_packet_begin + 1)
				% CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE;
			feedback_sender->history_packet_len--;
			send_feedback_history = true;
			// remember it for tail resends; a new packet restarts the schedule
			memcpy(feedback_sender->history_last_packet, history_buf, history_buf_size);
			feedback_sender->history_last_size = history_buf_size;
			feedback_sender->history_last_event_count = history_event_count;
			feedback_sender->history_last_seq_num = history_packet_seq_num;
			feedback_sender->history_last_sent_ms = now_ms;
			feedback_sender->history_tail_resends = 0;
		}
		else if(feedback_sender->history_last_size > 0
			&& feedback_sender->history_tail_resends < FEEDBACK_HISTORY_TAIL_COUNT
			&& now_ms >= feedback_sender->history_last_sent_ms + feedback_history_tail_ms[feedback_sender->history_tail_resends])
		{
			// nothing new since the last history packet: send it again with the same sequence number
			history_buf_size = feedback_sender->history_last_size;
			history_event_count = feedback_sender->history_last_event_count;
			history_packet_seq_num = feedback_sender->history_last_seq_num;
			memcpy(history_buf, feedback_sender->history_last_packet, history_buf_size);
			feedback_sender->history_tail_resends++;
			send_feedback_history = true;
		}
		chiaki_mutex_unlock(&feedback_sender->state_mutex);

		for(uint8_t i = 0; i < CHIAKI_FEEDBACK_PAD_COUNT; i++)
			if(send_state_mask & (1U << i))
				feedback_sender_send_state(feedback_sender, i, &states_now[i]);

		if(send_feedback_history)
			feedback_sender_send_history_packet(feedback_sender, history_packet_seq_num, history_event_count, history_buf, history_buf_size);

		err = chiaki_mutex_lock(&feedback_sender->state_mutex);
		if(err != CHIAKI_ERR_SUCCESS)
			return NULL;
		if(send_state_mask)
		{
			for(uint8_t i = 0; i < CHIAKI_FEEDBACK_PAD_COUNT; i++)
				if(send_state_mask & (1U << i))
					feedback_sender->controller_state_prev[i] = states_now[i];
			last_feedback_state_ms = chiaki_time_now_monotonic_ms();
		}
	}

	chiaki_mutex_unlock(&feedback_sender->state_mutex);

	return NULL;
}
