/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef __COMMON_H
#define __COMMON_H

#include "debug.h"
#include <iostream>
#include <os.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <algorithm>
#include <chrono>
#include <concepts>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <type_traits>

enum
{
	BYTE_0,
	BYTE_1,
	BYTE_2,
	BYTE_3,
	BYTE_4,
	BYTE_5,
	BYTE_6,
	BYTE_7,
	BYTE_8,
	BYTE_9,
	BYTE_10,
	BYTE_11,
	BYTE_12,
	BYTE_13,
	BYTE_14,
	BYTE_15,
};

#define RETRY_COUNT 3

// A request collides when another process reaches the AMC without sharing this process's bus lock
// (e.g. a container given its own copy of the device node): the AMC answers whichever request it saw
// last, so one side reads the other's response. A collided request is sent at most this many times.
inline constexpr int AMC_TRANSIENT_ATTEMPTS = 8;
// How long a response that answers another request is followed by this request's own, when it is a
// stale one rather than another process's: the AMC answers at once. Kept short, as every read meanwhile
// can take the other process's next response.
inline constexpr auto AMC_FOREIGN_REPLY_WAIT = std::chrono::milliseconds{20};
// The wait for a response while another process uses the AMC: one read. Every further read can only take
// the other process's response, which it then has to ask for again.
inline constexpr auto AMC_CONTENDED_WAIT = std::chrono::milliseconds{110};
// The shortest gap between two sends of one request: the shortest PT2 DSP0240 allows
// (PT1 max + 2 * PT4 max).
inline constexpr auto AMC_RESEND_GAP_MIN = std::chrono::milliseconds{300};
// Bounds of the random pause before the first retry; the upper bound doubles for each later one,
// up to AMC_RETRY_DELAY_CAP. The pauses must be allowed to grow to seconds: one long pause lets
// the other process finish its whole sequence, while short ones keep the two colliding (with two
// processes colliding on one AMC, a 1 s cap took about four times as many collisions as a 4 s one,
// and failed one read in three).
inline constexpr auto AMC_RETRY_DELAY_MIN = std::chrono::milliseconds{20};
inline constexpr auto AMC_RETRY_DELAY_MAX = std::chrono::milliseconds{250};
inline constexpr auto AMC_RETRY_DELAY_CAP = std::chrono::milliseconds{4000};
// How long a process sharing the bus lock waits for it before it reports the card's AMC data as
// unavailable for that command. Covers the longest AMC operation of a discovery, first-use
// MCTP/PLDM init plus the FRU read (about 2.4 s); a firmware update holds the bus far
// longer and is not waited out.
inline constexpr auto AMC_BUS_WAIT = std::chrono::seconds{5};
// The bus stays locked while a request is sent again after collisions, so its pauses together are
// bounded; requests that do not collide run as long as the operation needs (a large FRU table is read
// in many parts), and each response counts as progress for the hang watchdog.
inline constexpr auto AMC_EXCHANGE_RETRY_BUDGET = std::chrono::milliseconds{4000};
static_assert(AMC_EXCHANGE_RETRY_BUDGET >= AMC_RETRY_DELAY_CAP);
// Time this process may spend on collided attempts and their pauses, summed over every AMC card,
// request and operation, within one AMC_COLLISION_WINDOW. Only collision time counts, so the
// retries that read the data are not cut short by the work around them, while other processes
// that keep using the AMCs stall a command by at most this much, however many cards it reads; a
// long-running command (--loop) gets the budget again in each window.
inline constexpr auto AMC_COLLISION_BUDGET = std::chrono::milliseconds{10000};
inline constexpr auto AMC_COLLISION_WINDOW = std::chrono::seconds{30};
// How long a firmware version read from the AMC is reused instead of read again.
inline constexpr auto AMC_VERSION_REUSE = std::chrono::seconds{10};

/**
 * @brief The collision time this process has left, shared by every AMC card and thread
 */
class AmcCollisionBudget
{
public:
	/** @brief Gives the full budget again once the current AMC_COLLISION_WINDOW has passed */
	void refillIfDue() noexcept;

	/**
	 * @brief Charges time spent on a collided attempt and takes a pause out of what is left
	 *
	 * @param[in] spent  Time the collided attempt took
	 * @param[in] wanted Pause the caller would like before retrying
	 *
	 * @retval The pause to take, shortened to what the budget has left; zero when less than
	 *         AMC_RETRY_DELAY_MIN is left, and then nothing is taken for it
	 */
	[[nodiscard]] std::chrono::milliseconds take(std::chrono::milliseconds spent,
												 std::chrono::milliseconds wanted) noexcept;

	/**
	 * @brief Reports what the budget has left
	 *
	 * @retval The time left; zero or less when it is spent
	 */
	[[nodiscard]] std::chrono::milliseconds left() noexcept;

	/** @brief Gives the full budget again and starts a new window; for tests */
	void reset() noexcept;

private:
	std::mutex mutex;
	std::chrono::milliseconds remaining{AMC_COLLISION_BUDGET};
	std::chrono::steady_clock::time_point windowStart{};
};

/**
 * @brief Returns the process-wide AMC collision budget
 *
 * @retval The budget
 */
[[nodiscard]] AmcCollisionBudget &amcCollisionBudget() noexcept;

/**
 * @brief What a card lease puts on the requests to its card's AMC
 *
 * Held by the card rather than the thread, so it follows the lease whichever thread holds it.
 */
class AmcLeaseLimits
{
public:
	/** @brief Records that a lease holds the card's bus; called each time it locks it */
	void start() noexcept { active = true; }

	/** @brief Records that the lease released the bus; requests are refused until it starts again */
	void stop() noexcept { active = false; }

	/**
	 * @brief Reports whether a lease holds the card's bus
	 *
	 * @retval true  A lease holds it, so requests may be sent
	 * @retval false None does
	 */
	[[nodiscard]] bool held() const noexcept { return active; }

	/** @brief Records that a response answered another request */
	void noteCollision() noexcept { collisionSeen = true; }

	/**
	 * @brief Reports whether a response answered another request since clearCollisions()
	 *
	 * A failed init is started again only then: another failure would just repeat.
	 *
	 * @retval true  Another process used the AMC meanwhile
	 * @retval false No collision was seen
	 */
	[[nodiscard]] bool collided() const noexcept { return collisionSeen; }

	/** @brief Forgets the collisions seen so far */
	void clearCollisions() noexcept { collisionSeen = false; }

private:
	// Only the thread holding the card's lease touches these.
	bool active = false;
	bool collisionSeen = false;
};

/**
 * @brief Sets what an AMC request that got its response calls, to show the hang watchdog progress
 *
 * Set by the executable, which owns the watchdog; the library may be a separate module.
 *
 * @param[in] hook The function, or nullptr for none
 */
void amcSetProgressHook(void (*hook)() noexcept) noexcept;

/**
 * @brief Calls the hook set by amcSetProgressHook(), if any
 */
void amcNoteProgress() noexcept;

/**
 * @brief Picks the pause before sending a collided AMC request again
 *
 * Two processes that collided on the AMC run the same command sequence with the same timing,
 * so after a fixed pause they collide again. A random pause lets one of them finish first.
 *
 * @param[in] attempt 1-based number of the attempt that just failed
 *
 * @retval A random duration between AMC_RETRY_DELAY_MIN and AMC_RETRY_DELAY_MAX * 2^(attempt - 1),
 *         and at most AMC_RETRY_DELAY_CAP
 */
[[nodiscard]] std::chrono::milliseconds amcRetryDelay(int attempt);

/**
 * @brief Picks a random first MCTP/PLDM instance ID for a card
 *
 * Processes that start at the same moment would otherwise number their requests identically,
 * so a reply to one would pass every check as a reply to the other.
 *
 * @retval A random instance ID between 1 and 31 (instance IDs are 5 bits; 0 is not used)
 */
[[nodiscard]] uint8_t amcRandomInstanceId();

uint8_t crc8Smbus(const uint8_t *data, size_t len);
uint32_t pldmPkgCrc32(const uint8_t *data, size_t len);
void hexdump(const uint8_t buff[], unsigned int len);
unsigned int bytesToInt(uint8_t byte1, uint8_t byte2, uint8_t byte3, uint8_t byte4);

#endif // __COMMON_H
