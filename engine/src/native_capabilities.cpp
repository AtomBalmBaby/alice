//
// Native capability entry points remaining after the Mission 11 decomposition.
//
// The consolidated native capabilities were decomposed into smaller translation
// units (Mission 11): the shared primitives, the bash capability, the
// file-manipulation capability, the file-reading capability, the Git status
// capability and the file-search capability each live in their own file. What
// remains here is the file-namespace operation resolution and the
// file-manipulation settings validation. Every definition in this file is
// unique across the translation units: no capability implementation exists
// here twice.
//

#include "alice/engine/native_capabilities.h"
#include "alice/engine/native_capability_support.h"
#include <string>
#include <string_view>

namespace alice::engine::capabilities
{
// The genuinely shared primitives live in engine/include/alice/engine/
// native_capability_support.h and engine/src/native_capability_support.cpp.
// The file-namespace entry points remain here.
FileOperation fileOperationFromName(std::string_view name)
{
    if (name == "write")
        return FileOperation::Write;

    if (name == "edit")
        return FileOperation::Edit;

    if (name == "append")
        return FileOperation::Append;

    if (name == "delete")
        return FileOperation::Delete;

    if (name == "move")
        return FileOperation::Move;

    if (name == "copy")
        return FileOperation::Copy;

    if (name == "list")
        return FileOperation::List;

    if (name == "stat")
        return FileOperation::Stat;

    return FileOperation::Unknown;
}

bool FileManipulationSettings::validate(std::string& message) const
{
    message.clear();

    if (maximumReadBytes == 0 || maximumWriteBytes == 0 || maximumListEntries == 0)
    {
        message = "a file-manipulation boundary must be positive";
        return false;
    }

    if (maximumEdits == 0)
    {
        message = "the edit bound must be positive";
        return false;
    }

    if (transferChunkBytes == 0)
    {
        message = "the transfer increment must be positive";
        return false;
    }

    if (maximumConcurrentWorkers == 0)
    {
        message = "the concurrent execution bound must be positive";
        return false;
    }

    if (operationTimeout.count() <= 0)
    {
        message = "the execution timeout must be positive";
        return false;
    }

    return true;
}
} // namespace alice::engine::capabilities
