/*
 * Copyright (C) 2025-2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 */

#include "printer.h"
#include "debug.h"
#include "absent.h"
#include <string>
#include <vector>
#include <map>
#include <memory>

using namespace std;

/**
 * @brief Constructor for the Printer base class.
 */
Printer::Printer() {}

/**
 * @brief Constructor for the JsonPrinter class.
 */
JsonPrinter::JsonPrinter() : Printer() {}

/**
 * @brief Print a JSON object with pretty formatting (4 spaces indentation).
 *
 * @param jsonObj Pointer to the JSON object to print.
 */
void JsonPrinter::print(nlohmann::ordered_json *jsonObj)
{
	// Programs read JSON: a value is absent or not. The text printers say why.
	PRINT("{}\n", jsonText(jsonForData(*jsonObj), 4).c_str()); // Pretty print JSON with 4 spaces
}

/**
 * @brief Constructor for the TextPrinter class.
 */
TextPrinter::TextPrinter() : Printer() {}

/**
 * @brief Print a JSON object as key-value pairs in text format.
 *
 * @param jsonObj Pointer to the JSON object to print.
 */
void TextPrinter::print(nlohmann::ordered_json *jsonObj)
{
	for (auto &item : jsonObj->items()) {
		PRINT("{}: {}\n", item.key().c_str(), jsonText(item.value()).c_str()); // Print key-value pairs
	}
}
