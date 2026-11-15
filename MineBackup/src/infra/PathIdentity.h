#pragma once

#include <filesystem>
#include <string>

namespace PathIdentity {
enum class Relation { Same, Different, Unknown };
struct Comparison { Relation relation=Relation::Unknown; std::string diagnostic; };
Comparison Compare(const std::filesystem::path& left, const std::filesystem::path& right,
    bool probeProspective = false);

// 统一处理已存在路径和即将创建路径，供发现、配置和安全校验共用。
std::filesystem::path NormalizeExistingOrProspectivePath(
	const std::filesystem::path& path);

std::wstring BuildPathIdentityKey(const std::filesystem::path& path);

bool PathsEqual(
	const std::filesystem::path& left,
	const std::filesystem::path& right);

// 按路径组件比较；尚不存在的祖先通过目标卷临时探针判断。
// 无法确认命名规则时抛出异常，使创建/恢复的安全检查明确失败。
bool IsEqualOrDescendant(
	const std::filesystem::path& candidate,
	const std::filesystem::path& ancestor);

} // namespace PathIdentity
