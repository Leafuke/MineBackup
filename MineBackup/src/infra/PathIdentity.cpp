#include "NativePath.h"
#include "PathIdentity.h"
#include "RestoreTree.h"

#include <system_error>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#endif

namespace PathIdentity {
Comparison Compare(const NativeFs::path& left,const NativeFs::path& right,bool probeProspective) {
    try {
        auto a=NormalizeExistingOrProspectivePath(NativePath::Logical(left));
        auto b=NormalizeExistingOrProspectivePath(NativePath::Logical(right));
        if(a==b) return {Relation::Same,{}};
        if(NativeFs::exists(a) && NativeFs::exists(b))
            return {NativeFs::equivalent(a,b)?Relation::Same:Relation::Different,{}};
        if(probeProspective) {
            std::string error;auto same=RestoreTree::SameProspectivePath(a,b,error);
            if(same) return {*same?Relation::Same:Relation::Different,{}};
            return {Relation::Unknown,std::move(error)};
        }
        return {Relation::Unknown,"Path does not exist; an explicit directory-name probe is required."};
    } catch(const std::exception& e) {return {Relation::Unknown,e.what()};}
}
namespace {

#ifdef _WIN32

// Windows 路径大小写归一化的唯一入口。
// 使用 LOCALE_NAME_INVARIANT + LCMAP_UPPERCASE（不带 LCMAP_LINGUISTIC_CASING），
// 即操作系统文件系统所用的大小写表，与用户 locale 完全无关；
// std::towlower 受进程 C locale 影响（中文等环境下仅覆盖 ASCII），必须弃用。
std::wstring FoldWindowsPathCase(std::wstring_view value) {
	// 两阶段：先查询所需缓冲区大小，再执行映射。
	// 大小写映射可能扩展字符串（如 ß -> SS），不能假设输出长度等于输入长度。
	const int sourceLength = static_cast<int>(value.size());
	const int required = LCMapStringEx(
		LOCALE_NAME_INVARIANT,
		LCMAP_UPPERCASE,
		value.data(),
		sourceLength,
		nullptr,
		0,
		nullptr,
		nullptr,
		0);
	if (required <= 0) {
		// 极端情况下映射失败时返回原值，保证调用方仍能得到稳定（大小写敏感）的行为。
		return std::wstring(value);
	}

	std::wstring folded(static_cast<size_t>(required), L'\0');
	const int mapped = LCMapStringEx(
		LOCALE_NAME_INVARIANT,
		LCMAP_UPPERCASE,
		value.data(),
		sourceLength,
		folded.data(),
		static_cast<int>(folded.size()),
		nullptr,
		nullptr,
		0);
	if (mapped <= 0) {
		return std::wstring(value);
	}

	// 返回值可能计入结尾空字符；路径本身不含 NUL，安全裁剪。
	folded.resize(static_cast<size_t>(mapped));
	while (!folded.empty() && folded.back() == L'\0') {
		folded.pop_back();
	}
	return folded;
}

#endif

} // namespace

NativeFs::path NormalizeExistingOrProspectivePath(
	const NativeFs::path& path) {
	std::error_code error;
	const auto canonical = NativeFs::weakly_canonical(path, error);
    if (!error) {
        auto normalized=canonical.lexically_normal();
#ifdef _WIN32
        // Ask existing handles for their actual spelling, rather than treating
        // all Windows directories as case insensitive.
        auto prefix=normalized; NativeFs::path suffix;
        while(!prefix.empty() && !NativeFs::exists(prefix,error)) {
            auto parent=prefix.parent_path();if(parent==prefix)break;
            suffix=suffix.empty()?prefix.filename():prefix.filename()/suffix;prefix=parent;
        }
        HANDLE handle=CreateFileW(NativePath::Io(prefix).c_str(),FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr);
        if(handle!=INVALID_HANDLE_VALUE) {
            std::wstring value(32768,L'\0');auto length=GetFinalPathNameByHandleW(handle,value.data(),static_cast<DWORD>(value.size()),FILE_NAME_NORMALIZED|VOLUME_NAME_DOS);
            CloseHandle(handle);
            if(length && length<value.size()) {value.resize(length);return (suffix.empty()?NativePath::Logical(value):NativePath::Logical(value)/suffix).lexically_normal();}
        }
#else
        // realpath on a case-folding Linux mount can preserve an alias's input
        // spelling. Resolve existing components by identity without writing.
        NativeFs::path exact=normalized.root_path();
        for(const auto& part:normalized.relative_path()) {
            const auto wanted=RestoreTree::Identity(exact/part);
            bool found=false;
            if(wanted) {
                std::error_code scanError;
                NativeFs::directory_iterator it(exact,scanError),end;
                while(!scanError && it!=end) {
                    if(RestoreTree::Identity(it->path())==wanted) {exact/=it->path().filename();found=true;break;}
                    it.increment(scanError);
                }
            }
            if(!found)exact/=part;
        }
        return exact.lexically_normal();
#endif
        return normalized;
    }

	// 目标可能尚不存在；绝对路径加词法归一化仍能稳定处理新建 Config 目录。
	error.clear();
	const auto absolute = NativeFs::absolute(path, error);
	return (error ? path : absolute).lexically_normal();
}

std::wstring BuildPathIdentityKey(const NativeFs::path& path) {
    const auto normalized = NormalizeExistingOrProspectivePath(path);
#ifdef _WIN32
    // Preserve the legacy key on ordinary Windows directories, while honoring
    // a case-sensitive parent for each existing or prospective component.
    auto parent = normalized.root_path();
    NativeFs::path key = FoldWindowsPathCase(parent.wstring());
    bool sensitive = false;
    for (const auto& component : normalized.relative_path()) {
        HANDLE handle = CreateFileW(NativePath::Io(parent).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            struct CaseInformation { ULONG flags; } info{};
            if (GetFileInformationByHandleEx(handle,
                    static_cast<FILE_INFO_BY_HANDLE_CLASS>(23), &info, sizeof(info)))
                sensitive = (info.flags & 1) != 0;
            else {
                const auto error = GetLastError();
                sensitive = error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED
                    && error != ERROR_INVALID_FUNCTION;
            } // Unknown semantics must not merge resource keys.

            CloseHandle(handle);
        }
        auto value = component.wstring();
        key /= sensitive ? value : FoldWindowsPathCase(value);
        parent /= component;
    }
    return key.wstring();
#else
    return normalized.wstring();
#endif
}

bool PathsEqual(
	const NativeFs::path& left,
	const NativeFs::path& right) {
    const auto result=Compare(left,right);
    if(result.relation!=Relation::Unknown) return result.relation==Relation::Same;
    // Compatibility for callers without authority to create probes. Creation
    // safety must use Compare(...,true), not this legacy prospective fallback.
    return BuildPathIdentityKey(left) == BuildPathIdentityKey(right);
}

bool IsEqualOrDescendant(
	const NativeFs::path& candidate,
	const NativeFs::path& ancestor) {
	const auto normalizedCandidate =
		NormalizeExistingOrProspectivePath(candidate);
	const auto normalizedAncestor =
		NormalizeExistingOrProspectivePath(ancestor);

    // Existing aliases must use object identity, including case-sensitive
    // Windows directories and case-folding POSIX mounts.
    std::error_code inspect;
    if(NativeFs::exists(normalizedAncestor,inspect) && !inspect) {
        auto cursor=normalizedCandidate;
        while(!cursor.empty()) {
            if(Compare(cursor,normalizedAncestor).relation==Relation::Same)return true;
            auto parent=cursor.parent_path();if(parent==cursor)break;cursor=parent;
        }
        return false;
    }

    // A prospective ancestor has no object yet. Compare the candidate prefix
    // on its actual volume instead of inferring name rules from the host OS.
    NativeFs::path prefix;
    auto candidatePart=normalizedCandidate.begin();
    for(auto part=normalizedAncestor.begin();part!=normalizedAncestor.end();++part,++candidatePart) {
        if(candidatePart==normalizedCandidate.end())return false;
        prefix/=*candidatePart;
    }
    const auto result=Compare(prefix,normalizedAncestor,true);
    if(result.relation==Relation::Unknown)
        throw std::runtime_error("Cannot establish prospective path containment: "+result.diagnostic);
    return result.relation==Relation::Same;
}

} // namespace PathIdentity
