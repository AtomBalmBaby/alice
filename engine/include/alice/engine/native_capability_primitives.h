#ifndef ALICE_ENGINE_NATIVE_CAPABILITY_PRIMITIVES_H
#define ALICE_ENGINE_NATIVE_CAPABILITY_PRIMITIVES_H

//
// Shared capability primitives for the native capability translation units
// (Mission 11 source decomposition).
//
// Declaration construction, argument access and refusal construction are
// common to every native capability implementation: the managed bash, file
// manipulation, file reading, file searching and Git capabilities all build
// their declarations and refusals through these primitives. They live in one
// internal namespace so the extracted translation units share one authoritative
// implementation instead of duplicating it. The behaviour is exactly the
// previously established one: the primitives were extracted unchanged from the
// consolidated native capability implementation.
//

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"

namespace alice::engine::capabilities::internal
{

protocol::ParameterDeclaration parameter(const std::string& name, const std::string& type,
                                         const std::string& description, bool required,
                                          bool hasDefault = false, protocol::Value defaultValue = protocol::Value());

protocol::OperationDeclaration operation(const std::string& name, const std::string& description,
                                         const std::string& resultType,
                                         std::vector<protocol::ParameterDeclaration> parameters,
                                         bool streamed);

protocol::ProtocolError failure(protocol::ProtocolFailure kind, const std::string& message,
                                bool executed, bool retryable);

std::int64_t integerArgument(const protocol::Value& arguments, const std::string& name, std::int64_t fallback);

std::string stringArgument(const protocol::Value& arguments, const std::string& name, const std::string& fallback);

bool booleanArgument(const protocol::Value& arguments, const std::string& name, bool fallback);

// One refusal. The outcome carries the structured failure and the caller's error reports the
// same failure, so a refusal is stated consistently at both surfaces rather than only at
// one of them.
protocol::InvocationOutcome refusal(protocol::ProtocolError& error, protocol::ProtocolFailure kind,
                                    const std::string& message, bool executed, bool retryable);

void closeFile(std::FILE*& file);

std::string posixError(int code);

// The requested bound, limited by the configured maximum rather than silently
// accommodated beyond it.
std::size_t boundedRequest(std::int64_t requested, std::size_t maximum);

}

#endif // ALICE_ENGINE_NATIVE_CAPABILITY_PRIMITIVES_H