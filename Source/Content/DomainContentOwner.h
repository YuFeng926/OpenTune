#pragma once
#include "ContentKey.h"
#include <memory>

namespace OpenTune {

struct EditableContentSnapshot;

class DomainContentOwner
{
public:
    virtual ~DomainContentOwner() = default;

    virtual ContentKey contentKey() const = 0;
    virtual std::shared_ptr<const EditableContentSnapshot> snapshotContent() const = 0;
};

} // namespace OpenTune
