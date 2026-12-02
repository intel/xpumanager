/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef _AMCLIB_H
#define _AMCLIB_H

#include <atomic>
#include <mutex>
#include <span>
#include <vector>
#include <string>
#include <utility>
#include "pldm.h"

enum amcErrCodes
{
	AMC_SUCCESS = 0x00,
	AMC_ERROR = 0x01,
	AMC_ERROR_PERMISSION = 0x02, // Caller lacks permission to access the AMC device (e.g. non-root)
	AMC_UP_TO_DATE = 0x03		 // The one component asked for is installed at the same or a newer version
};

enum oemVrsync
{
	OEM_VR_SYNC_PAUSE = 0x01,
	OEM_VR_SYNC_RESUME = 0x02
};

struct amcSensorInfo
{
	uint16_t sensorId;
	double sensorReading;
	sensorUnits sensorUnit;
};

class LIBXPUM_API amclib
{
private:
	enum cardStates
	{
		CARD_UNINIT = 0,
		CARD_READY,
		CARD_FAILED
	};

	// One AMC operation's hold on a card: the card's in-process mutex and its I2C bus lock,
	// both released when the lease goes out of scope. It adopts an already locked mutex and
	// holds only raw pointers, so the exported amclib needs no dll-interface for it.
	class CardLease
	{
	public:
		CardLease() = default;
		CardLease(std::mutex *lockedMutex, pldm *leasedCard) noexcept : mutex(lockedMutex), card(leasedCard) {}
		~CardLease()
		{
			releaseBus();
			if (mutex != nullptr) {
				mutex->unlock();
			}
		}
		CardLease(const CardLease &) = delete;
		CardLease &operator=(const CardLease &) = delete;
		CardLease(CardLease &&other) noexcept
			: mutex(std::exchange(other.mutex, nullptr)), card(std::exchange(other.card, nullptr)),
			  busHeld(std::exchange(other.busHeld, false))
		{}
		CardLease &operator=(CardLease &&) = delete;

		[[nodiscard]] explicit operator bool() const noexcept { return card != nullptr; }
		[[nodiscard]] pldm *operator->() const noexcept { return card; }

		/**
		 * @brief Releases the card's bus; does nothing if already released
		 */
		void releaseBus() noexcept
		{
			if (card != nullptr && busHeld) {
				card->unlockBus();
				card->mLeaseLimits.stop();
				busHeld = false;
			}
		}

		/**
		 * @brief Records that lockBus() locked the card's bus again
		 */
		void busRelocked() noexcept
		{
			busHeld = true;
			card->mLeaseLimits.start();
		}

	private:
		std::mutex *mutex = nullptr;
		pldm *card = nullptr;
		// The bus is released once only, whether by releaseBus() or when the lease ends.
		bool busHeld = true;
	};

	pldm **pldmobj;
	std::vector<amcCardInfo> *amcDeviceList;
	int numCards;
	// Per-card lazy init state. Each card's I2C device is opened only when that card is
	// first used, and locked only while an operation runs, so separate processes can work
	// on separate cards and take turns on the same card.
	std::atomic<int> *cardState;
	std::mutex *cardMutex;

	[[nodiscard]] CardLease acquireCard(uint32_t cardNum);
	[[nodiscard]] bool lockBus(uint32_t cardNum, pldm *card);
	[[nodiscard]] std::string cardLabel(uint32_t cardNum) const;

public:
	amclib();
	~amclib();

	/**
	 * @brief Sets what each AMC request that got its response calls, so a long but healthy read shows progress
	 *
	 * For the executable's hang watchdog, which the library cannot reach itself when it is a
	 * separate module.
	 *
	 * @param[in] hook The function, or nullptr for none
	 */
	static void setProgressHook(void (*hook)() noexcept) noexcept;
	int amcInitialize();
	int amcEnumFirmwares();
	int amcFirmwareFlash(uint32_t cardNum, const char *pkgFilePath, uint16_t compIdFilter = 0,
						 bool forceUpdate = false);
	int amcFirmwareProgress(uint32_t cardNum);
	int amcGetIndex(const std::string &gpuBDF);
	std::string amcGetGpuBdf(uint32_t cardNum) const;
	std::string amcGetDevicePath(uint32_t cardNum) const;
	void amcPrefetch(std::span<const AmcPrefetchRequest> requests);
	int amcGetCardInfo(std::string gpuBDF, std::string &serialNumStr, std::string &versionStr);
	int amcGetSensorInfoBySensorId(int deviceIndex, uint16_t sensorId, std::vector<amcSensorInfo> &sensorInfo);
	int oemVrsync(uint8_t cmd);
	int amcGetSerialNumber(uint8_t card_num, char *serialNumber, size_t *bufferSize);
	int amcGetPartNumber(uint8_t card_num, char *partNumber, size_t *bufferSize);
	int amcGetTdp(uint8_t card_num, char *tdp, size_t *bufferSize);
	int amcGetSvnState(uint8_t cardNum, amcSvnState &state);
	amcSvnCommit amcCommitSvn(uint32_t cardNum, std::vector<uint16_t> &committed);
	int amcGetVersion(uint8_t card_num, char *amc_version, size_t *bufferSize);
	int amcGpuReset(uint32_t cardNum);
	int amcReadFile(int deviceIndex, uint16_t filePdrId, std::vector<uint8_t> &fileData);
};

#endif
