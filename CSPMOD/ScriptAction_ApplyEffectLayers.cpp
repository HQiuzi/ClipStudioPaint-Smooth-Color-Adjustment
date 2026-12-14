#include "ScriptAction_ApplyEffectLayers.h"
#include "ScratchCanvasUI.h"
#include <objbase.h>

#include "CspData.h"
#include "LayerObject.h"
#include "HostUndoTransaction.h"
#include "AppSettings.h"

#include <SDL3/SDL.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "EffectLayerProgress.h"
#include "duilib/duilib.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

namespace
{
using LayerPath = std::vector<int>;

struct ForwardWork
{
    bool measure = false;
    unsigned long long commands = 0;
    double milliseconds = 0;
};
thread_local ForwardWork forwardWork;

void RunStructuralCommand(void (*command)())
{
    if (!forwardWork.measure)
    {
        command();
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    command();
    forwardWork.milliseconds += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    ++forwardWork.commands;
}

struct SourceLayer
{
    uintptr_t ptr = 0;
    LayerPath path;
};

struct GroupState
{
    LayerObject layer;
    bool open = false;
    bool locked = false;
};

struct LayerState
{
    uintptr_t ptr = 0;
    bool visible = false;
    bool maskVisible = false;
    bool clipping = false;
    bool locked = false;
    uint16_t opacity = 0x100;
    uint32_t blendMode = 0;
};

struct TreeShapeEntry
{
    LayerPath path;
    uintptr_t ptr = 0;
    bool isGroup = false;
    bool isAdjust = false;
    bool mutableLeaf = false;
    int childCount = 0;
};

bool GetLayerAtPath(const LayerPath& path, LayerObject& result)
{
    LayerObject current = LayerObject::GetCurrentRoot();
    if (!current.CheckPtr())
        return false;

    for (int index : path)
    {
        const int childCount = current.GetChildLayerCount();
        if (index < 0 || index >= childCount)
            return false;
        current = current.GetChildAt_TopToBottom(index);
        if (!current.CheckPtr())
            return false;
    }

    result = current;
    return true;
}

bool FindLayerPathRecursive(LayerObject parent, uintptr_t targetPtr, LayerPath& path)
{
    const int childCount = parent.GetChildLayerCount();
    for (int index = 0; index < childCount; ++index)
    {
        LayerObject child = parent.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr())
            continue;

        path.push_back(index);
        if (child.ptr == targetPtr)
            return true;

        if (child.IsGroup() && FindLayerPathRecursive(child, targetPtr, path))
            return true;
        path.pop_back();
    }
    return false;
}

bool FindLayerPath(uintptr_t targetPtr, LayerPath& path)
{
    path.clear();
    LayerObject root = LayerObject::GetCurrentRoot();
    if (!root.CheckPtr() || targetPtr == 0)
        return false;
    if (root.ptr == targetPtr)
        return true;
    return FindLayerPathRecursive(root, targetPtr, path);
}

bool FindLayer(uintptr_t targetPtr, LayerObject& result)
{
    LayerPath path;
    if (!FindLayerPath(targetPtr, path))
        return false;
    return GetLayerAtPath(path, result);
}

bool GetParentAndIndex(const LayerPath& childPath, LayerObject& parent, int& index)
{
    if (childPath.empty())
        return false;

    LayerPath parentPath = childPath;
    index = parentPath.back();
    parentPath.pop_back();
    return GetLayerAtPath(parentPath, parent);
}

bool GetDirectChildPointers(LayerObject parent, std::set<uintptr_t>& children)
{
    children.clear();
    if (!parent.CheckPtr())
        return false;

    const int childCount = parent.GetChildLayerCount();
    for (int index = 0; index < childCount; ++index)
    {
        LayerObject child = parent.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr())
            return false;
        children.insert(child.ptr);
    }
    return static_cast<int>(children.size()) == childCount;
}

// After the host folds the temporary history stack, it may replace the result
// layer object and move it to a different tree path.  The original siblings
// survive the operation, so the one new direct child is a stable way to find
// the committed result without relying on a stale index path.
bool FindCommittedResult(uintptr_t parentPtr,
                         const std::set<uintptr_t>& originalChildren,
                         bool expectGroup,
                         LayerObject& result)
{
    LayerObject parent;
    if (!FindLayer(parentPtr, parent))
        return false;

    LayerObject candidate;
    int candidateCount = 0;
    for (int index = 0; index < parent.GetChildLayerCount(); ++index)
    {
        LayerObject child = parent.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr())
            return false;
        if (originalChildren.find(child.ptr) != originalChildren.end() ||
            child.IsGroup() != expectGroup)
        {
            continue;
        }
        candidate = child;
        ++candidateCount;
    }

    if (candidateCount != 1)
        return false;
    result = candidate;
    return true;
}

void CollectSelectedLayersRecursive(LayerObject parent, LayerPath& path,
                                    std::vector<SourceLayer>& selected)
{
    const int childCount = parent.GetChildLayerCount();
    for (int index = 0; index < childCount; ++index)
    {
        LayerObject child = parent.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr())
            continue;

        path.push_back(index);
        if (child.IsSelected())
            selected.push_back({ child.ptr, path });
        if (child.IsGroup())
            CollectSelectedLayersRecursive(child, path, selected);
        path.pop_back();
    }
}

std::vector<SourceLayer> CollectSelectedLayers()
{
    std::vector<SourceLayer> selected;
    LayerObject root = LayerObject::GetCurrentRoot();
    if (!root.CheckPtr())
        return selected;

    LayerPath path;
    CollectSelectedLayersRecursive(root, path, selected);
    return selected;
}

bool FindClippingTarget(const SourceLayer& source, LayerObject& target, LayerPath& targetPath)
{
    LayerObject parent;
    int sourceIndex = -1;
    if (!GetParentAndIndex(source.path, parent, sourceIndex))
        return false;

    const int childCount = parent.GetChildLayerCount();
    for (int index = sourceIndex + 1; index < childCount; ++index)
    {
        LayerObject candidate = parent.GetChildAt_TopToBottom(index);
        if (!candidate.CheckPtr())
            return false;
        if (candidate.HasLayerClippingMask())
            continue;

        target = candidate;
        targetPath = source.path;
        targetPath.back() = index;
        return true;
    }
    return false;
}

void CollectGroupStatesRecursive(LayerObject parent, std::vector<GroupState>& states)
{
    const int childCount = parent.GetChildLayerCount();
    for (int index = 0; index < childCount; ++index)
    {
        LayerObject child = parent.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr() || !child.IsGroup())
            continue;

        states.push_back({ child, child.IsGroupOpen(), child.IsLocked() });
        CollectGroupStatesRecursive(child, states);
    }
}

std::vector<GroupState> CollectGroupStates()
{
    std::vector<GroupState> states;
    LayerObject root = LayerObject::GetCurrentRoot();
    if (root.CheckPtr())
        CollectGroupStatesRecursive(root, states);
    return states;
}

std::vector<GroupState> CollectGroupSubtreeStates(LayerObject group)
{
    std::vector<GroupState> states;
    if (!group.CheckPtr() || !group.IsGroup())
        return states;

    states.push_back({ group, group.IsGroupOpen(), group.IsLocked() });
    CollectGroupStatesRecursive(group, states);
    return states;
}

void CollectLeafLayerPointers(LayerObject group,
                               std::vector<uintptr_t>& leafPtrs)
{
    if (!group.CheckPtr() || !group.IsGroup())
        return;

    const int childCount = group.GetChildLayerCount();
    for (int index = 0; index < childCount; ++index)
    {
        LayerObject child = group.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr())
            continue;
        // Match the original "Apply Effects Group" protection semantics:
        // a locked group protects its complete subtree, and a locked leaf is
        // retained in the copied group without being rendered into.
        if (child.IsLocked())
            continue;
        if (child.IsGroup())
        {
            CollectLeafLayerPointers(child, leafPtrs);
        }
        else if (!child.IsAdjustLayer())
        {
            leafPtrs.push_back(child.ptr);
        }
    }
}

bool CaptureTreeShapeRecursive(LayerObject node, LayerPath& path,
                               bool protectedByLockedAncestor,
                               std::vector<TreeShapeEntry>& shape)
{
    if (!node.CheckPtr())
        return false;

    const bool isGroup = node.IsGroup();
    const bool isAdjust = node.IsAdjustLayer();
    const bool protectedNode = protectedByLockedAncestor || node.IsLocked();
    shape.push_back({
        path,
        node.ptr,
        isGroup,
        isAdjust,
        !isGroup && !isAdjust && !protectedNode,
        isGroup ? node.GetChildLayerCount() : 0
    });

    if (!isGroup)
        return true;

    const int childCount = node.GetChildLayerCount();
    for (int index = 0; index < childCount; ++index)
    {
        LayerObject child = node.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr())
            return false;
        path.push_back(index);
        if (!CaptureTreeShapeRecursive(child, path, protectedNode, shape))
            return false;
        path.pop_back();
    }
    return true;
}

bool CaptureTreeShape(LayerObject group, std::vector<TreeShapeEntry>& shape)
{
    shape.clear();
    if (!group.CheckPtr() || !group.IsGroup())
        return false;
    LayerPath path;
    return CaptureTreeShapeRecursive(group, path, false, shape);
}

bool GetLayerAtRelativePath(LayerObject root, const LayerPath& path,
                            LayerObject& result)
{
    if (!root.CheckPtr())
        return false;
    result = root;
    for (int index : path)
    {
        if (!result.IsGroup() || index < 0 ||
            index >= result.GetChildLayerCount())
        {
            return false;
        }
        result = result.GetChildAt_TopToBottom(index);
        if (!result.CheckPtr())
            return false;
    }
    return true;
}

bool ValidateTreeShape(uintptr_t groupPtr,
                       const std::vector<TreeShapeEntry>& shape)
{
    LayerObject root;
    if (!FindLayer(groupPtr, root) || !root.IsGroup())
        return false;

    for (const TreeShapeEntry& expected : shape)
    {
        LayerObject actual;
        if (!GetLayerAtRelativePath(root, expected.path, actual) ||
            actual.IsGroup() != expected.isGroup ||
            actual.IsAdjustLayer() != expected.isAdjust)
        {
            return false;
        }
        if (expected.isGroup)
        {
            if (actual.ptr != expected.ptr ||
                actual.GetChildLayerCount() != expected.childCount)
            {
                return false;
            }
        }
        else if (!expected.mutableLeaf && actual.ptr != expected.ptr)
        {
            return false;
        }
    }
    return true;
}

void RestoreGroupStates(const std::vector<GroupState>& states)
{
    for (const GroupState& saved : states)
    {
        LayerObject layer = saved.layer;
        if (layer.CheckPtr() && layer.IsGroup())
        {
            layer.SetLocked(false);
            layer.SetGroupOpen(saved.open);
            layer.SetLocked(saved.locked);
        }
    }
}

void CloseAllGroupsRecursive(LayerObject parent)
{
    const int childCount = parent.GetChildLayerCount();
    for (int index = 0; index < childCount; ++index)
    {
        LayerObject child = parent.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr() || !child.IsGroup())
            continue;

        CloseAllGroupsRecursive(child);
        // The host emits UI and history-adjacent notifications even when a
        // group is already folded.  The operation still requires every group
        // to be closed before a clipping copy is moved, but skipping a no-op
        // state write avoids repeatedly refreshing a large, already-folded
        // tree for each target leaf.
        if (child.IsGroupOpen())
            child.SetGroupOpen(false);
    }
}

void CloseAllGroups()
{
    LayerObject root = LayerObject::GetCurrentRoot();
    if (root.CheckPtr())
        CloseAllGroupsRecursive(root);
}

bool OpenAncestors(const LayerPath& path)
{
    LayerObject current = LayerObject::GetCurrentRoot();
    if (!current.CheckPtr())
        return false;

    for (size_t depth = 0; depth + 1 < path.size(); ++depth)
    {
        const int index = path[depth];
        if (index < 0 || index >= current.GetChildLayerCount())
            return false;
        current = current.GetChildAt_TopToBottom(index);
        if (!current.CheckPtr() || !current.IsGroup())
            return false;
        current.SetGroupOpen(true);
    }
    return true;
}

bool AreAdjacent(uintptr_t upperPtr, uintptr_t lowerPtr)
{
    LayerPath upperPath;
    LayerPath lowerPath;
    if (!FindLayerPath(upperPtr, upperPath) || !FindLayerPath(lowerPtr, lowerPath))
        return false;
    if (upperPath.size() != lowerPath.size() || upperPath.empty())
        return false;
    if (!std::equal(upperPath.begin(), upperPath.end() - 1, lowerPath.begin()))
        return false;
    return upperPath.back() + 1 == lowerPath.back();
}

bool PathComesBefore(const LayerPath& left, const LayerPath& right)
{
    return std::lexicographical_compare(
        left.begin(), left.end(), right.begin(), right.end());
}

bool DuplicateLayer(LayerObject original, LayerObject& copy)
{
    copy = LayerObject{};

    LayerPath originalPath;
    if (!FindLayerPath(original.ptr, originalPath) || !OpenAncestors(originalPath))
        return false;

    LayerObject parent;
    int originalIndex = -1;
    if (!GetParentAndIndex(originalPath, parent, originalIndex))
        return false;

    const int oldCount = parent.GetChildLayerCount();
    std::set<uintptr_t> oldChildren;
    if (!GetDirectChildPointers(parent, oldChildren))
        return false;

    const uintptr_t parentPtr = parent.ptr;
    original.SetSelect();
    RunStructuralCommand(LayerObject::Duplicate);

    if (!FindLayer(parentPtr, parent) || parent.GetChildLayerCount() != oldCount + 1)
        return false;

    LayerObject current = LayerObject::GetCurrentLayer();
    LayerObject candidate;
    int newLayerCount = 0;
    for (int index = 0; index < parent.GetChildLayerCount(); ++index)
    {
        LayerObject child = parent.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr() || oldChildren.find(child.ptr) != oldChildren.end())
            continue;
        candidate = child;
        ++newLayerCount;
        if (current.ptr == child.ptr)
            copy = child;
    }

    if (newLayerCount != 1)
        return false;
    if (copy.ptr == 0)
        copy = candidate;
    return copy.CheckPtr() && copy.ptr != original.ptr;
}

bool MoveLayerImmediatelyAbove(uintptr_t movingPtr, uintptr_t targetPtr)
{
    for (int attempt = 0; attempt < 4096; ++attempt)
    {
        if (AreAdjacent(movingPtr, targetPtr))
            return true;

        LayerObject moving;
        LayerPath movingPath;
        LayerPath targetPath;
        if (!FindLayer(movingPtr, moving) ||
            !FindLayerPath(movingPtr, movingPath) ||
            !FindLayerPath(targetPtr, targetPath))
            return false;
        if (movingPath.empty() || targetPath.empty())
            return false;
        if (!OpenAncestors(movingPath) || !OpenAncestors(targetPath))
            return false;

        const LayerPath oldPath = movingPath;
        moving.SetSelect();
        const bool sameParent = movingPath.size() == targetPath.size() &&
            std::equal(movingPath.begin(), movingPath.end() - 1, targetPath.begin());
        if (sameParent)
        {
            if (movingPath.back() < targetPath.back())
                RunStructuralCommand(LayerObject::MoveDown);
            else
                RunStructuralCommand(LayerObject::MoveUp);
        }
        else if (PathComesBefore(movingPath, targetPath))
        {
            // With the target ancestors open, MoveDown follows the visible
            // layer tree and can carry a root-level copy into nested groups.
            RunStructuralCommand(LayerObject::MoveDown);
        }
        else
        {
            return false;
        }

        if (!FindLayerPath(movingPtr, movingPath) || movingPath == oldPath)
            return false;
    }
    return false;
}

bool RefreshClippingLayer(uintptr_t layerPtr, uintptr_t targetPtr)
{
    if (!AreAdjacent(layerPtr, targetPtr))
        return false;

    LayerObject layer;
    LayerPath oldPath;
    LayerPath movedPath;
    if (!FindLayer(layerPtr, layer) || !FindLayerPath(layerPtr, oldPath))
        return false;
    if (!OpenAncestors(oldPath))
        return false;

    LayerObject parent;
    int index = -1;
    if (!GetParentAndIndex(oldPath, parent, index) ||
        parent.GetChildLayerCount() < 2)
    {
        return false;
    }

    // Stay inside the same parent.  Moving upward from the first child can
    // pull a clipping layer out of its group, so use the available neighbour.
    const bool moveUpFirst = index > 0;
    layer.SetSelect();
    if (moveUpFirst)
        RunStructuralCommand(LayerObject::MoveUp);
    else
        RunStructuralCommand(LayerObject::MoveDown);

    LayerPath expectedMovedPath = oldPath;
    expectedMovedPath.back() += moveUpFirst ? -1 : 1;
    if (!FindLayerPath(layerPtr, movedPath) || movedPath != expectedMovedPath)
        return false;

    if (!FindLayer(layerPtr, layer))
        return false;
    layer.SetSelect();
    if (moveUpFirst)
        RunStructuralCommand(LayerObject::MoveDown);
    else
        RunStructuralCommand(LayerObject::MoveUp);

    LayerPath restoredPath;
    return FindLayerPath(layerPtr, restoredPath) &&
        restoredPath == oldPath && AreAdjacent(layerPtr, targetPtr);
}

bool RefreshLayerState(uintptr_t layerPtr)
{
    LayerObject layer;
    LayerPath originalPath;
    LayerPath movedPath;
    if (!FindLayer(layerPtr, layer) || !FindLayerPath(layerPtr, originalPath))
        return false;
    if (!OpenAncestors(originalPath))
        return false;

    LayerObject parent;
    int index = -1;
    if (!GetParentAndIndex(originalPath, parent, index) ||
        parent.GetChildLayerCount() < 2)
    {
        return false;
    }

    const bool moveUpFirst = index > 0;
    layer.SetSelect();
    if (moveUpFirst)
        RunStructuralCommand(LayerObject::MoveUp);
    else
        RunStructuralCommand(LayerObject::MoveDown);

    LayerPath expectedMovedPath = originalPath;
    expectedMovedPath.back() += moveUpFirst ? -1 : 1;
    if (!FindLayerPath(layerPtr, movedPath) || movedPath != expectedMovedPath)
        return false;

    if (!FindLayer(layerPtr, layer))
        return false;
    layer.SetSelect();
    if (moveUpFirst)
        RunStructuralCommand(LayerObject::MoveDown);
    else
        RunStructuralCommand(LayerObject::MoveUp);

    LayerPath restoredPath;
    return FindLayerPath(layerPtr, restoredPath) &&
        restoredPath == originalPath;
}

bool RefreshViaStablePair(uintptr_t upperPtr, uintptr_t lowerPtr)
{
    if (!AreAdjacent(upperPtr, lowerPtr))
        return false;

    LayerObject upper;
    LayerObject lower;
    LayerPath upperPath;
    LayerPath lowerPath;
    if (!FindLayer(upperPtr, upper) || !FindLayer(lowerPtr, lower) ||
        !upper.IsGroup() || !lower.IsGroup() ||
        !FindLayerPath(upperPtr, upperPath) ||
        !FindLayerPath(lowerPtr, lowerPath))
    {
        return false;
    }

    const bool upperWasOpen = upper.IsGroupOpen();
    const bool lowerWasOpen = lower.IsGroupOpen();
    upper.SetGroupOpen(false);
    lower.SetGroupOpen(false);

    upper.SetSelect();
    RunStructuralCommand(LayerObject::MoveDown);

    LayerPath movedUpperPath;
    LayerPath movedLowerPath;
    const bool swapped = FindLayerPath(upperPtr, movedUpperPath) &&
        FindLayerPath(lowerPtr, movedLowerPath) &&
        movedUpperPath == lowerPath && movedLowerPath == upperPath;

    if (swapped && FindLayer(upperPtr, upper))
    {
        upper.SetSelect();
        RunStructuralCommand(LayerObject::MoveUp);
    }

    LayerPath restoredUpperPath;
    LayerPath restoredLowerPath;
    const bool restored = swapped &&
        FindLayerPath(upperPtr, restoredUpperPath) &&
        FindLayerPath(lowerPtr, restoredLowerPath) &&
        restoredUpperPath == upperPath && restoredLowerPath == lowerPath;

    if (FindLayer(upperPtr, upper) && upper.IsGroup())
        upper.SetGroupOpen(upperWasOpen);
    if (FindLayer(lowerPtr, lower) && lower.IsGroup())
        lower.SetGroupOpen(lowerWasOpen);
    return restored;
}

bool ValidateVisibleClippingSuffix(LayerObject parent, int targetIndex,
                                   const std::vector<SourceLayer>& sources)
{
    std::set<uintptr_t> selectedPointers;
    int topSelectedIndex = std::numeric_limits<int>::max();
    for (const SourceLayer& source : sources)
    {
        selectedPointers.insert(source.ptr);
        topSelectedIndex = std::min(topSelectedIndex, source.path.back());
    }

    if (topSelectedIndex < 0 || topSelectedIndex >= targetIndex)
        return false;

    for (int index = topSelectedIndex; index < targetIndex; ++index)
    {
        LayerObject child = parent.GetChildAt_TopToBottom(index);
        if (!child.CheckPtr() || !child.HasLayerClippingMask())
            return false;
        if (selectedPointers.find(child.ptr) == selectedPointers.end() && child.IsVisible())
            return false;
    }
    return true;
}

LayerState CaptureLayerState(LayerObject layer)
{
    return {
        layer.ptr,
        layer.IsVisible(),
        layer.IsLayerMaskVisible(),
        layer.HasLayerClippingMask(),
        layer.IsLocked(),
        layer.GetOpacity(),
        layer.GetBlendMode()
    };
}

void RestoreLayerStates(const std::vector<LayerState>& states)
{
    for (const LayerState& saved : states)
    {
        LayerObject layer;
        if (!FindLayer(saved.ptr, layer))
            continue;

        layer.SetLocked(false);
        layer.SetVisibility(saved.visible);
        layer.SetLayerMaskVisibility(saved.maskVisible);
        layer.SetLayerClippingMask(saved.clipping);
        layer.SetOpacity(saved.opacity);
        layer.SetBlendMode(saved.blendMode);
        layer.SetLocked(saved.locked);
    }
}

bool ApplyLayerState(uintptr_t layerPtr, const LayerState& saved,
                     uintptr_t refreshUpperPtr, uintptr_t refreshLowerPtr)
{
    LayerObject layer;
    if (!FindLayer(layerPtr, layer))
        return false;

    layer.SetLocked(false);
    layer.SetVisibility(saved.visible);
    layer.SetLayerMaskVisibility(saved.maskVisible);
    layer.SetLayerClippingMask(saved.clipping);
    layer.SetOpacity(saved.opacity);
    layer.SetBlendMode(saved.blendMode);

    if (!RefreshViaStablePair(refreshUpperPtr, refreshLowerPtr))
        return false;
    if (!FindLayer(layerPtr, layer))
        return false;

    layer.SetLocked(saved.locked);
    return layer.IsVisible() == saved.visible &&
        layer.IsLayerMaskVisible() == saved.maskVisible &&
        layer.HasLayerClippingMask() == saved.clipping &&
        layer.IsLocked() == saved.locked &&
        layer.GetOpacity() == saved.opacity &&
        layer.GetBlendMode() == saved.blendMode;
}

void RestoreSourceSelection(const std::vector<SourceLayer>& sources)
{
    bool first = true;
    for (const SourceLayer& sourceInfo : sources)
    {
        LayerObject source;
        if (!FindLayer(sourceInfo.ptr, source))
            continue;
        if (first)
        {
            source.SetSelect();
            first = false;
        }
        else
        {
            source.AddSelect();
        }
    }
}

void QuarantineNewChildren(uintptr_t parentPtr,
                           const std::set<uintptr_t>& originalChildren)
{
    LayerObject parent;
    if (!FindLayer(parentPtr, parent))
        return;

    std::vector<uintptr_t> newChildren;
    const int childCount = parent.GetChildLayerCount();
    for (int index = 0; index < childCount; ++index)
    {
        LayerObject child = parent.GetChildAt_TopToBottom(index);
        if (child.CheckPtr() && originalChildren.find(child.ptr) == originalChildren.end())
            newChildren.push_back(child.ptr);
    }

    for (uintptr_t childPtr : newChildren)
    {
        LayerObject child;
        if (!FindLayer(childPtr, child))
            continue;
        child.SetLocked(false);
        child.SetVisibility(false);
        child.SetLayerClippingMask(false);
        if (child.IsGroup())
            child.SetGroupOpen(false);
    }

    for (uintptr_t childPtr : newChildren)
    {
        if (!RefreshLayerState(childPtr))
            SDL_Log("Apply Effects Layer could not refresh a quarantined work layer");
    }

    for (uintptr_t childPtr : newChildren)
    {
        LayerObject child;
        if (!FindLayer(childPtr, child))
            continue;
        child.SetLocked(true);
    }
}

bool HideAndLockLayers(const std::vector<uintptr_t>& layerPtrs)
{
    for (uintptr_t layerPtr : layerPtrs)
    {
        LayerObject layer;
        if (!FindLayer(layerPtr, layer))
            return false;
        layer.SetLocked(false);
        layer.SetVisibility(false);
    }

    for (uintptr_t layerPtr : layerPtrs)
    {
        LayerObject layer;
        if (!FindLayer(layerPtr, layer) || layer.IsVisible())
            return false;
        layer.SetLocked(true);
        if (!layer.IsLocked())
            return false;
    }
    return true;
}

bool PrepareTargetCopy(uintptr_t copyPtr, uintptr_t originalTargetPtr)
{
    if (!MoveLayerImmediatelyAbove(copyPtr, originalTargetPtr))
        return false;

    LayerObject copy;
    if (!FindLayer(copyPtr, copy))
        return false;
    copy.SetLocked(false);
    copy.SetVisibility(true);
    copy.SetLayerClippingMask(false);
    if (copy.IsGroup())
        copy.SetGroupOpen(false);

    if (!RefreshLayerState(copyPtr) || !FindLayer(copyPtr, copy))
        return false;
    return !copy.IsLocked() && copy.IsVisible() && !copy.HasLayerClippingMask();
}

bool PrepareSourceCopy(uintptr_t copyPtr, uintptr_t lowerWorkPtr,
                       uintptr_t refreshUpperPtr = 0,
                       uintptr_t refreshLowerPtr = 0)
{
    LayerObject copy;
    if (!FindLayer(copyPtr, copy))
        return false;
    copy.SetLocked(false);
    copy.SetVisibility(true);
    // A duplicated source inherits its clipping flag.  Clear it before a
    // cross-parent move so the host moves only this layer, not a clipping chain.
    copy.SetLayerClippingMask(false);

    if (!MoveLayerImmediatelyAbove(copyPtr, lowerWorkPtr) || !FindLayer(copyPtr, copy))
        return false;
    copy.SetLayerClippingMask(true);
    const bool refreshed = refreshUpperPtr != 0 && refreshLowerPtr != 0
        ? RefreshViaStablePair(refreshUpperPtr, refreshLowerPtr)
        : RefreshClippingLayer(copyPtr, lowerWorkPtr);
    if (!refreshed || !FindLayer(copyPtr, copy))
        return false;
    return !copy.IsLocked() && copy.IsVisible() && copy.HasLayerClippingMask();
}

bool ValidateWorkStack(uintptr_t targetCopyPtr,
                       const std::vector<uintptr_t>& sourceCopyPtrs)
{
    uintptr_t lowerPtr = targetCopyPtr;
    for (uintptr_t sourcePtr : sourceCopyPtrs)
    {
        if (!AreAdjacent(sourcePtr, lowerPtr))
            return false;
        lowerPtr = sourcePtr;
    }
    return true;
}

bool MergeWorkStack(uintptr_t parentPtr, uintptr_t targetCopyPtr,
                    const std::vector<uintptr_t>& sourceCopyPtrs,
                    uintptr_t& resultPtr)
{
    resultPtr = 0;
    LayerObject parent;
    if (!FindLayer(parentPtr, parent))
        return false;

    std::set<uintptr_t> beforeChildren;
    if (!GetDirectChildPointers(parent, beforeChildren))
        return false;
    const int beforeCount = parent.GetChildLayerCount();
    const int workCount = static_cast<int>(sourceCopyPtrs.size()) + 1;

    std::set<uintptr_t> workPtrs;
    workPtrs.insert(targetCopyPtr);
    workPtrs.insert(sourceCopyPtrs.begin(), sourceCopyPtrs.end());
    if (static_cast<int>(workPtrs.size()) != workCount)
        return false;
    for (uintptr_t workPtr : workPtrs)
    {
        if (beforeChildren.find(workPtr) == beforeChildren.end())
            return false;
    }

    LayerObject targetCopy;
    if (!FindLayer(targetCopyPtr, targetCopy))
        return false;
    targetCopy.SetSelect();
    for (uintptr_t sourcePtr : sourceCopyPtrs)
    {
        LayerObject sourceCopy;
        if (!FindLayer(sourcePtr, sourceCopy))
            return false;
        sourceCopy.AddSelect();
    }

    RunStructuralCommand(LayerObject::MergeSelect);

    if (!FindLayer(parentPtr, parent) ||
        parent.GetChildLayerCount() != beforeCount - workCount + 1)
        return false;

    std::set<uintptr_t> afterChildren;
    if (!GetDirectChildPointers(parent, afterChildren))
        return false;

    // Depending on the target type, the host either creates a new layer or
    // reuses one of the selected work layers for the merge result.  In both
    // cases every untouched sibling must survive and exactly one output layer
    // must remain in place of the complete work stack.
    for (uintptr_t beforePtr : beforeChildren)
    {
        if (workPtrs.find(beforePtr) == workPtrs.end() &&
            afterChildren.find(beforePtr) == afterChildren.end())
            return false;
    }

    std::vector<uintptr_t> resultCandidates;
    for (uintptr_t afterPtr : afterChildren)
    {
        if (workPtrs.find(afterPtr) != workPtrs.end() ||
            beforeChildren.find(afterPtr) == beforeChildren.end())
        {
            resultCandidates.push_back(afterPtr);
        }
    }
    if (resultCandidates.size() != 1)
        return false;

    resultPtr = resultCandidates.front();
    LayerObject current = LayerObject::GetCurrentLayer();
    if (!current.CheckPtr() || current.ptr != resultPtr)
        SDL_Log("Apply Effects Layer merge result was not the current layer");

    LayerObject result;
    return FindLayer(resultPtr, result);
}

bool MergeLayerDown(uintptr_t parentPtr, uintptr_t upperPtr,
                    uintptr_t lowerPtr, uintptr_t& resultPtr)
{
    resultPtr = 0;
    if (!AreAdjacent(upperPtr, lowerPtr))
        return false;

    LayerObject parent;
    if (!FindLayer(parentPtr, parent))
        return false;

    std::set<uintptr_t> beforeChildren;
    if (!GetDirectChildPointers(parent, beforeChildren))
        return false;
    const int beforeCount = parent.GetChildLayerCount();

    std::set<uintptr_t> workPtrs = { upperPtr, lowerPtr };
    if (workPtrs.size() != 2)
        return false;
    for (uintptr_t workPtr : workPtrs)
    {
        if (beforeChildren.find(workPtr) == beforeChildren.end())
            return false;
    }

    LayerObject upper;
    if (!FindLayer(upperPtr, upper))
        return false;
    upper.SetSelect();
    RunStructuralCommand(LayerObject::MergeDown);

    if (!FindLayer(parentPtr, parent) ||
        parent.GetChildLayerCount() != beforeCount - 1)
        return false;

    std::set<uintptr_t> afterChildren;
    if (!GetDirectChildPointers(parent, afterChildren))
        return false;

    for (uintptr_t beforePtr : beforeChildren)
    {
        if (workPtrs.find(beforePtr) == workPtrs.end() &&
            afterChildren.find(beforePtr) == afterChildren.end())
        {
            return false;
        }
    }

    std::vector<uintptr_t> resultCandidates;
    for (uintptr_t afterPtr : afterChildren)
    {
        if (workPtrs.find(afterPtr) != workPtrs.end() ||
            beforeChildren.find(afterPtr) == beforeChildren.end())
        {
            resultCandidates.push_back(afterPtr);
        }
    }
    if (resultCandidates.size() != 1)
        return false;

    resultPtr = resultCandidates.front();
    LayerObject result;
    return FindLayer(resultPtr, result) &&
        !result.IsGroup() && !result.IsAdjustLayer();
}

bool PrepareLeafForEffect(uintptr_t layerPtr, LayerState& saved,
                          uintptr_t refreshUpperPtr,
                          uintptr_t refreshLowerPtr)
{
    LayerObject layer;
    if (!FindLayer(layerPtr, layer) || layer.IsGroup() || layer.IsAdjustLayer())
        return false;

    saved = CaptureLayerState(layer);
    layer.SetLocked(false);
    layer.SetVisibility(true);
    layer.SetLayerMaskVisibility(false);
    layer.SetLayerClippingMask(false);
    layer.SetOpacity(0x100);
    layer.SetBlendMode(0);

    if (!RefreshViaStablePair(refreshUpperPtr, refreshLowerPtr) ||
        !FindLayer(layerPtr, layer))
        return false;
    return !layer.IsLocked() && layer.IsVisible() &&
        !layer.IsLayerMaskVisible() && !layer.HasLayerClippingMask() &&
        layer.GetOpacity() == 0x100 && layer.GetBlendMode() == 0;
}

bool ApplySourceToLeaf(uintptr_t sourcePtr, uintptr_t& targetPtr,
                       uintptr_t workGroupPtr, uintptr_t originalGroupPtr)
{
    LayerObject source;
    LayerObject target;
    LayerPath originalTargetPath;
    if (!FindLayer(sourcePtr, source) || source.IsGroup() || source.IsLocked() ||
        !FindLayer(targetPtr, target) || target.IsGroup() ||
        target.IsAdjustLayer() || !FindLayerPath(targetPtr, originalTargetPath))
    {
        return false;
    }

    LayerState targetState;
    if (!PrepareLeafForEffect(targetPtr, targetState,
                              workGroupPtr, originalGroupPtr))
        return false;

    LayerObject sourceCopy;
    if (!DuplicateLayer(source, sourceCopy))
    {
        ApplyLayerState(targetPtr, targetState,
                        workGroupPtr, originalGroupPtr);
        return false;
    }

    CloseAllGroups();
    if (!PrepareSourceCopy(sourceCopy.ptr, targetPtr,
                           workGroupPtr, originalGroupPtr))
    {
        ApplyLayerState(targetPtr, targetState,
                        workGroupPtr, originalGroupPtr);
        return false;
    }

    LayerPath targetPath;
    LayerObject targetParent;
    int targetIndex = -1;
    if (!FindLayerPath(targetPtr, targetPath) ||
        !GetParentAndIndex(targetPath, targetParent, targetIndex))
    {
        return false;
    }

    uintptr_t resultPtr = 0;
    if (!MergeLayerDown(targetParent.ptr, sourceCopy.ptr, targetPtr, resultPtr))
        return false;

    LayerPath resultPath;
    if (!FindLayerPath(resultPtr, resultPath) || resultPath != originalTargetPath)
        return false;
    if (!ApplyLayerState(resultPtr, targetState,
                         workGroupPtr, originalGroupPtr))
        return false;
    if (!FindLayerPath(resultPtr, resultPath) || resultPath != originalTargetPath)
        return false;

    targetPtr = resultPtr;
    return true;
}

bool NormalizeResult(uintptr_t resultPtr)
{
    LayerObject result;
    if (!FindLayer(resultPtr, result) || result.IsGroup() || result.IsAdjustLayer())
        return false;

    result.SetLocked(false);
    result.SetVisibility(true);
    result.SetLayerClippingMask(false);
    result.SetOpacity(0x100);
    if (!RefreshLayerState(resultPtr) || !FindLayer(resultPtr, result))
        return false;

    return !result.IsGroup() && !result.IsAdjustLayer() &&
        !result.IsLocked() && result.IsVisible() &&
        !result.HasLayerClippingMask() && result.GetOpacity() == 0x100 &&
        result.GetBlendMode() == 0;
}

void RefreshHostWindow()
{
    const HWND window = reinterpret_cast<HWND>(CspData::GetNativeWindowHandle());
    if (!::IsWindow(window))
        return;

    ::RedrawWindow(window, nullptr, nullptr,
        RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}
}

namespace
{
using Result = ScriptAction_ApplyEffectLayers::Result;

struct MergeSelection
{
    std::vector<SourceLayer> sources;
    LayerObject target;
    LayerObject parent;
};

// Keep values only. The user may close or switch documents between menu clicks.
// Never dereference a layer object captured by an earlier invocation.
struct TransferLayer
{
    int children;
    bool group, adjustment, clipped, locked, visible, mask, maskVisible;
    uint16_t opacity;
    uint32_t blend;

    bool operator==(const TransferLayer& other) const
    {
        return std::tie(children, group, adjustment, clipped, locked, visible, mask, maskVisible, opacity, blend)
            == std::tie(other.children, other.group, other.adjustment, other.clipped, other.locked,
                        other.visible, other.mask, other.maskVisible, other.opacity, other.blend);
    }
};

struct CanvasTransfer
{
    uintptr_t root = 0, target = 0, parent = 0;
    void* document = nullptr;
    uint32_t width = 0, height = 0;
    std::vector<SourceLayer> sources;
    std::vector<TransferLayer> layers;
    std::vector<std::wstring> names;
    std::set<uintptr_t> siblings;
};

std::atomic_flag running = ATOMIC_FLAG_INIT;
bool busy = false;

bool DescribeLayer(LayerObject layer, std::vector<TransferLayer>& layers)
{
    if (!layer.CheckPtr())
        return false;
    const bool group = layer.IsGroup();
    const int count = group ? layer.GetChildLayerCount() : 0;
    // Native paste can rename the group and its children. Compare their
    // ordered structure and compositing attributes instead of display names.
    layers.push_back({count, group, layer.IsAdjustLayer(),
        layer.HasLayerClippingMask(), layer.IsLocked(), layer.IsVisible(), layer.HasLayerMask(),
        layer.IsLayerMaskVisible(), layer.GetOpacity(), layer.GetBlendMode()});
    for (int i = 0; i < count; ++i)
        if (!DescribeLayer(layer.GetChildAt_TopToBottom(i), layers))
            return false;
    return true;
}

bool DescribeSelection(const MergeSelection& selection, std::vector<TransferLayer>& layers)
{
    if (!DescribeLayer(selection.target, layers))
        return false;
    for (const auto& source : selection.sources)
    {
        LayerObject live;
        if (!FindLayer(source.ptr, live) || !DescribeLayer(live, layers))
            return false;
    }
    return true;
}

Result ReadMergeSelection(MergeSelection& selection)
{
    auto& sources = selection.sources;
    sources = CollectSelectedLayers();
    if (sources.empty())
        return Result::InvalidSelection;

    uintptr_t clippingTargetPtr = 0;
    LayerPath clippingTargetPath;
    LayerPath sourceParentPath;

    for (const SourceLayer& sourceInfo : sources)
    {
        LayerObject source;
        if (!FindLayer(sourceInfo.ptr, source) || source.IsGroup() ||
            source.IsLocked() ||
            !source.HasLayerClippingMask() ||
            sourceInfo.path.empty())
            return Result::InvalidSelection;

        LayerObject target;
        LayerPath targetPath;
        if (!FindClippingTarget(sourceInfo, target, targetPath))
            return Result::InvalidSelection;

        LayerPath parentPath = sourceInfo.path;
        parentPath.pop_back();
        if (clippingTargetPtr == 0)
        {
            clippingTargetPtr = target.ptr;
            clippingTargetPath = targetPath;
            sourceParentPath = parentPath;
        }
        else if (target.ptr != clippingTargetPtr || parentPath != sourceParentPath)
        {
            return Result::InvalidSelection;
        }
    }

    auto& clippingTarget = selection.target;
    if (!FindLayer(clippingTargetPtr, clippingTarget))
        return Result::NoTargetLayers;
    const bool targetIsGroup = clippingTarget.IsGroup();
    const bool unsupportedTargetBlend = !targetIsGroup &&
        clippingTarget.GetBlendMode() != 0;
    if (clippingTarget.IsLocked() || !clippingTarget.IsVisible() ||
        clippingTarget.IsAdjustLayer() || unsupportedTargetBlend)
    {
        SDL_Log("Apply Effects Layer rejected target: locked=%d visible=%d adjust=%d blend=%u",
            clippingTarget.IsLocked() ? 1 : 0,
            clippingTarget.IsVisible() ? 1 : 0,
            clippingTarget.IsAdjustLayer() ? 1 : 0,
            static_cast<unsigned int>(clippingTarget.GetBlendMode()));
        return Result::NoTargetLayers;
    }

    if (targetIsGroup)
    {
        std::vector<uintptr_t> originalLeafPtrs;
        CollectLeafLayerPointers(clippingTarget, originalLeafPtrs);
        if (originalLeafPtrs.empty())
            return Result::NoTargetLayers;
    }

    auto& sourceParent = selection.parent;
    int clippingTargetIndex = -1;
    if (!GetParentAndIndex(clippingTargetPath, sourceParent, clippingTargetIndex) ||
        !ValidateVisibleClippingSuffix(sourceParent, clippingTargetIndex, sources))
        return Result::InvalidSelection;

    std::sort(sources.begin(), sources.end(),
        [](const SourceLayer& left, const SourceLayer& right)
        {
            return left.path.back() > right.path.back();
        });

    return Result::Success;
}
}

bool ScriptAction_ApplyEffectLayers::Available()
{
    return LayerObject::ApplyEffectAvailable();
}

namespace
{
struct LayerRename
{
    uintptr_t result;
    std::wstring name;
};

// Match by ordered position, so repeated names and user-authored copy suffixes
// survive. Validate the whole subtree before issuing any rename commands.
bool CollectRenames(LayerObject original, LayerObject result, std::vector<LayerRename>& changes)
{
    if (!original.CheckPtr() || !result.CheckPtr() || original.ptr == result.ptr ||
        original.IsGroup() != result.IsGroup())
        return false;
    if (original.GetName() != result.GetName())
        changes.push_back({result.ptr, std::wstring(original.GetName())});
    if (!original.IsGroup()) return true;
    const int count = original.GetChildLayerCount();
    if (count != result.GetChildLayerCount()) return false;
    for (int i = 0; i < count; ++i)
        if (!CollectRenames(original.GetChildAt_TopToBottom(i), result.GetChildAt_TopToBottom(i), changes))
            return false;
    return true;
}

bool RestoreResultNames(HWND owner, uintptr_t originalPtr, uintptr_t resultPtr,
                        const std::function<bool()>& sameDocument)
{
    namespace ui = ScratchCanvasUI;
    std::vector<LayerRename> changes;
    LayerObject original, result;
    auto inspect = [&] {
        changes.clear();
        return sameDocument() && FindLayer(originalPtr, original) && FindLayer(resultPtr, result) &&
               CollectRenames(original, result, changes);
    };
    if (!inspect()) { SDL_Log("Apply Effects Layer: name topology mismatch"); return false; }
    if (changes.empty()) return true;

    for (const auto& change : changes)
    {
        LayerObject layer;
        if (!sameDocument() || !FindLayer(change.result, layer)) return false;
        layer.SetSelect();
        auto selected = [&] { return sameDocument() && LayerObject::GetCurrentLayer().ptr == change.result; };
        // The host updates its active palette row when control returns to the
        // message loop, especially just after a progress window is dismissed.
        const bool ready = ui::Wait([&] { return !sameDocument() || (ui::CanEdit(owner) && selected()); }, 4000) && selected();
        const bool dispatched = ready && ui::RenameLayer(owner, change.name, selected);
        if (!dispatched || !ui::Wait([&] {
                if (!selected()) return true;
                auto current = LayerObject::GetCurrentLayer();
                return ui::CanEdit(owner) && current.GetName() == change.name;
            }, 4000) || !selected())
        {
            std::error_code ec;
            auto temp = std::filesystem::temp_directory_path(ec);
            if (!ec)
            {
                std::ofstream log(temp / "CSPMOD-layer-rename.log");
                log << "ready=" << ready << " dispatched=" << dispatched << " selected=" << selected()
                    << " editable=" << ui::CanEdit(owner) << " expectedUnits=" << change.name.size();
                if (selected())
                {
                    auto actual = LayerObject::GetCurrentLayer().GetName();
                    log << " actualUnits=" << actual.size() << " containsExpected="
                        << (actual.find(change.name) != std::wstring_view::npos);
                }
            }
            return false;
        }
    }
    if (!inspect() || !changes.empty()) return false;
    result.SetSelect();
    return true;
}

// Issue one native, undoable delete only after verifying the result, its parent
// and the exact multi-selection. Unselected clipping layers may share the parent.
Result RemoveOriginals(uintptr_t parentPtr, uintptr_t resultPtr, const std::vector<uintptr_t>& originals)
{
    namespace ui = ScratchCanvasUI;
    const auto root = LayerObject::GetCurrentRoot();
    const auto document = LayerObject::GetUndoModel();
    const HWND owner = reinterpret_cast<HWND>(CspData::GetNativeWindowHandle());
    LayerObject parent;
    std::set<uintptr_t> before;
    if (!root.ptr || !document || originals.empty() || !FindLayer(parentPtr, parent) ||
        !GetDirectChildPointers(parent, before) || !before.count(resultPtr))
        return Result::RemoveUnverified;
    std::set<uintptr_t> expected = before;
    std::set<uintptr_t> toRemove(originals.begin(), originals.end());
    if (toRemove.size() != originals.size() || toRemove.count(resultPtr)) return Result::RemoveUnverified;
    for (auto ptr : originals)
        if (!expected.erase(ptr)) return Result::RemoveUnverified;
    auto sameDocument = [&] {
        return LayerObject::GetCurrentRoot().ptr == root.ptr && LayerObject::GetUndoModel() == document;
    };
    if (!RestoreResultNames(owner, originals.front(), resultPtr, sameDocument))
        return Result::RenameUnverified;
    auto readChildren = [&](std::set<uintptr_t>& children) {
        LayerObject live;
        return sameDocument() && FindLayer(parentPtr, live) && GetDirectChildPointers(live, children);
    };
    auto ready = [&] {
        std::set<uintptr_t> children, selected;
        if (!readChildren(children) || children != before) return false;
        for (const auto& layer : CollectSelectedLayers()) selected.insert(layer.ptr);
        return selected == toRemove;
    };
    for (size_t i = 0; i < originals.size(); ++i)
    {
        LayerObject live;
        if (!sameDocument() || !FindLayer(originals[i], live) || live.IsLocked()) return Result::RemoveUnverified;
        if (i == 0) live.SetSelect(); else live.AddSelect();
    }
    const bool dispatched = ui::Invoke(owner, ui::Command::DeleteLayers, ready);
    if (dispatched) ui::Wait([&] {
        std::set<uintptr_t> children;
        return !sameDocument() || (readChildren(children) && children == expected);
    }, 3000);
    std::set<uintptr_t> after;
    LayerObject result;
    if (!readChildren(after) || !FindLayer(resultPtr, result)) return Result::RemoveUnverified;
    result.SetSelect();
    RefreshHostWindow();
    return after == expected ? Result::Success : Result::RemoveUnverified;
}

Result MergeHere(MergeSelection& selection, bool scratch, LayerObject& completed)
{
    auto& sources = selection.sources;
    auto& clippingTarget = selection.target;
    const bool targetIsGroup = clippingTarget.IsGroup();
    const uintptr_t clippingTargetPtr = clippingTarget.ptr;
    LayerObject sourceParent = selection.parent;
    const uintptr_t parentPtr = sourceParent.ptr;
    forwardWork = {};
    std::set<uintptr_t> originalChildren;
    if (!GetDirectChildPointers(sourceParent, originalChildren))
        return Result::OperationFailed;

    std::vector<LayerState> originalStates;
    originalStates.reserve(sources.size() + 1);
    for (const SourceLayer& sourceInfo : sources)
    {
        LayerObject source;
        if (!FindLayer(sourceInfo.ptr, source))
            return Result::OperationFailed;
        originalStates.push_back(CaptureLayerState(source));
    }
    originalStates.push_back(CaptureLayerState(clippingTarget));

    EffectLayerProgress progress;
    const std::vector<GroupState> groupStates = CollectGroupStates();
    std::vector<GroupState> workGroupStates;
    const bool targetGroupWasOpen = targetIsGroup &&
        clippingTarget.IsGroupOpen();
    bool originalsChanged = false;
    std::optional<HostUndoTransaction> undoTransaction;
    if (!scratch && AppSettings::GetApplyEffectLayersGroupUndo())
    {
        undoTransaction.emplace(L"\u5408\u5E76\u540E\u671F\u5C42");
        if (!undoTransaction->IsActive())
        {
            SDL_Log("Apply Effects Layer: grouped undo unavailable, using native history");
            undoTransaction.reset();
        }
    }
    forwardWork.measure = undoTransaction.has_value();
    if (!progress.Start(reinterpret_cast<HWND>(CspData::GetNativeWindowHandle()),
                        undoTransaction.has_value(), [](const wchar_t* id) -> std::wstring {
                            return ui::GlobalManager::Instance().Lang().GetStringViaID(id);
                        }))
        return Result::ProgressUnavailable;

    auto failOperation = [&](const char* stage, bool cancelled = false)
    {
        progress.Phase(L"STRID_EFFECT_RESTORING");
        // Undoing the group also reverts the layer state written through it,
        // so the manual restore is only needed when grouping was unavailable
        // or the rollback could not complete.
        const bool rolledBack = undoTransaction && undoTransaction->IsActive() && undoTransaction->Rollback();
        if (originalsChanged && !rolledBack)
            RestoreLayerStates(originalStates);
        // Rollback can destroy the work group and its captured layer objects.
        // Only touch a saved group after resolving it in the current document.
        for (const GroupState& saved : workGroupStates)
        {
            LayerObject live;
            if (FindLayer(saved.layer.ptr, live) && live.IsGroup())
            {
                live.SetLocked(false);
                live.SetGroupOpen(saved.open);
                live.SetLocked(saved.locked);
            }
        }
        QuarantineNewChildren(parentPtr, originalChildren);
        RestoreGroupStates(groupStates);
        RestoreSourceSelection(sources);
        SDL_Log("Apply Effects Layer failed during %s", stage);
        if (cancelled && rolledBack)
        {
            LayerObject liveParent;
            std::set<uintptr_t> children;
            if (FindLayer(parentPtr, liveParent) && GetDirectChildPointers(liveParent, children) &&
                children == originalChildren)
                return Result::Cancelled;
        }
        return Result::OperationFailed;
    };

    if (progress.CancelRequested())
        return Result::Cancelled;
    if (!FindLayer(clippingTargetPtr, clippingTarget))
        return failOperation("target lookup");
    LayerObject targetCopy;
    if (!DuplicateLayer(clippingTarget, targetCopy) ||
        !PrepareTargetCopy(targetCopy.ptr, clippingTargetPtr))
        return failOperation("target copy preparation");

    const uintptr_t targetCopyPtr = targetCopy.ptr;
    uintptr_t resultPtr = 0;
    if (targetIsGroup)
    {
        workGroupStates = CollectGroupSubtreeStates(targetCopy);
        if (workGroupStates.empty())
            return failOperation("work group state capture");
        workGroupStates.front().open = targetGroupWasOpen;

        std::vector<TreeShapeEntry> workGroupShape;
        if (!CaptureTreeShape(targetCopy, workGroupShape))
            return failOperation("work group topology capture");

        std::vector<uintptr_t> leafPtrs;
        CollectLeafLayerPointers(targetCopy, leafPtrs);
        if (leafPtrs.empty())
            return failOperation("work group leaf collection");

        progress.BeginSteps(L"STRID_EFFECT_MERGING", sources.size() * leafPtrs.size());
        for (const SourceLayer& sourceInfo : sources)
        {
            for (uintptr_t& leafPtr : leafPtrs)
            {
                if (progress.CancelRequested())
                    return failOperation("cancel before leaf merge", true);
                if (!ApplySourceToLeaf(sourceInfo.ptr, leafPtr,
                                       targetCopyPtr, clippingTargetPtr))
                    return failOperation("group leaf merge");
                progress.StepCompleted();
            }
        }

        progress.Phase(L"STRID_EFFECT_VERIFYING");
        if (!ValidateTreeShape(targetCopyPtr, workGroupShape))
            return failOperation("group topology validation");

        RestoreGroupStates(workGroupStates);
        resultPtr = targetCopyPtr;
    }
    else
    {
        CloseAllGroups();

        uintptr_t lowerWorkPtr = targetCopyPtr;
        std::vector<uintptr_t> sourceCopyPtrs;
        sourceCopyPtrs.reserve(sources.size());
        progress.BeginSteps(L"STRID_EFFECT_COPYING", sources.size());
        for (const SourceLayer& sourceInfo : sources)
        {
            if (progress.CancelRequested())
                return failOperation("cancel before source copy", true);
            LayerObject source;
            LayerObject sourceCopy;
            if (!FindLayer(sourceInfo.ptr, source) ||
                !DuplicateLayer(source, sourceCopy) ||
                !PrepareSourceCopy(sourceCopy.ptr, lowerWorkPtr))
                return failOperation("source copy preparation");

            sourceCopyPtrs.push_back(sourceCopy.ptr);
            lowerWorkPtr = sourceCopy.ptr;
            progress.StepCompleted();
        }

        if (!ValidateWorkStack(targetCopyPtr, sourceCopyPtrs))
            return failOperation("work stack validation");

        progress.Phase(L"STRID_EFFECT_NATIVE_MERGE");
        if (progress.CancelRequested())
            return failOperation("cancel before native merge", true);
        if (!MergeWorkStack(parentPtr, targetCopyPtr, sourceCopyPtrs, resultPtr))
            return failOperation("native merge");
        progress.Phase(L"STRID_EFFECT_VERIFYING");
    }

    LayerObject parentAfterMerge;
    std::set<uintptr_t> afterMergeChildren;
    if (!FindLayer(parentPtr, parentAfterMerge) ||
        !GetDirectChildPointers(parentAfterMerge, afterMergeChildren))
        return failOperation("merge result verification");
    for (uintptr_t originalPtr : originalChildren)
    {
        if (afterMergeChildren.find(originalPtr) == afterMergeChildren.end())
            return failOperation("original sibling verification");
    }

    if (!targetIsGroup && !NormalizeResult(resultPtr))
        return failOperation("result normalization");

    // Keep the finished copy above the complete clipping chain.  sources is
    // sorted from the lower adjustment layer to the upper one, so back() is
    // the topmost selected adjustment layer.
    if (sources.empty() ||
        !MoveLayerImmediatelyAbove(resultPtr, sources.back().ptr))
    {
        return failOperation("result placement");
    }

    std::vector<uintptr_t> backupPtrs;
    backupPtrs.reserve(sources.size() + 1);
    backupPtrs.push_back(clippingTargetPtr);
    for (const SourceLayer& sourceInfo : sources)
        backupPtrs.push_back(sourceInfo.ptr);

    // Restore the document's presentation state before committing.  The
    // original target group's lock is then deliberately overridden below,
    // because it is retained as a hidden, locked recovery copy.
    RestoreGroupStates(groupStates);
    RestoreGroupStates(workGroupStates);

    LayerObject result;
    if (!FindLayer(resultPtr, result))
        return failOperation("final result lookup");
    result.SetSelect();

    if (progress.CancelRequested())
        return failOperation("cancel before commit", true);
    if (undoTransaction)
    {
        progress.Finalizing(forwardWork.commands, forwardWork.milliseconds);
        if (!undoTransaction->Commit([&progress](HistoryPhase phase, std::size_t done, std::size_t total) {
                progress.HistoryUpdate(phase, done, total);
            }))
            return failOperation("history grouping");
    }

    // Commit rebuilds the host commands and may replace the result object, so
    // identify it by the new sibling rather than its pre-commit tree path.
    LayerObject committedResult;
    if (FindCommittedResult(parentPtr, originalChildren, targetIsGroup,
                            committedResult))
    {
        committedResult.SetLocked(false);
        committedResult.SetVisibility(true);
        if (targetIsGroup)
            committedResult.SetGroupOpen(targetGroupWasOpen);
        committedResult.SetSelect();
        completed = committedResult;

        // Do this after the structural composite is committed.  The host's
        // structural command then retains the pre-action presentation state,
        // while the narrowly scoped recovery observer restores it only when
        // this result itself is undone.
        if (scratch || !AppSettings::GetApplyEffectLayersKeepOriginals())
        {
            // The scratch canvas is discarded. In-place removal follows after the progress window closes.
        }
        else if (!HideAndLockLayers(backupPtrs))
        {
            SDL_Log("Apply Effects Layer: could not hide and lock recovery copies");
        }
        else if (undoTransaction)
        {
            std::vector<HostUndoTransaction::LayerPresentationState> presentationStates;
            presentationStates.reserve(originalStates.size());
            for (const LayerState& state : originalStates)
                presentationStates.push_back({ state.ptr, state.visible, state.locked });

            LayerObject committedParent;
            if (FindLayer(parentPtr, committedParent))
            {
                HostUndoTransaction::TrackPresentationRecovery(
                    presentationStates, committedResult, committedParent);
            }
        }
    }
    else
    {
        SDL_Log("Apply Effects Layer: committed result could not be re-resolved");
        return Result::OperationFailed;
    }
    RefreshHostWindow();
    progress.Complete();

    SDL_Log("Apply Effects Layer completed: %llu sources, target mode=%s",
        static_cast<unsigned long long>(sources.size()),
        targetIsGroup ? "preserved group" : "single layer");
    return Result::Success;
}

bool SameDocument(const CanvasTransfer &t)
{
    return LayerObject::GetCurrentRoot().ptr == t.root && LayerObject::GetUndoModel() == t.document;
}

bool CanvasMatches(const CanvasTransfer &t)
{
    uint32_t w = 0, h = 0;
    return CspData::GetCurrentProjCanvasSize(&w, &h) && w == t.width && h == t.height;
}

bool ClipboardFromPaint()
{
    DWORD pid = 0;
    const HWND clipboardOwner = GetClipboardOwner();
    return clipboardOwner && GetWindowThreadProcessId(clipboardOwner, &pid) && pid == GetCurrentProcessId();
}

bool SelectSources(const std::vector<SourceLayer> &sources, bool original)
{
    std::vector<LayerObject> selected;
    for (const auto &source : sources)
    {
        LayerObject layer;
        if (!GetLayerAtPath(source.path, layer) || (original && layer.ptr != source.ptr))
            return false;
        selected.push_back(layer);
    }
    for (size_t i = 0; i < selected.size(); ++i)
        if (i == 0)
            selected[i].SetSelect();
        else
            selected[i].AddSelect();
    return !selected.empty();
}

void CollectNames(LayerObject layer, std::vector<std::wstring> &names)
{
    names.emplace_back(layer.GetName());
    if (layer.IsGroup())
        for (int i = 0; i < layer.GetChildLayerCount(); ++i)
            CollectNames(layer.GetChildAt_TopToBottom(i), names);
}

bool DescribeNames(const MergeSelection &selection, std::vector<std::wstring> &names)
{
    CollectNames(selection.target, names);
    for (const auto &s : selection.sources)
    {
        LayerObject layer;
        if (!GetLayerAtPath(s.path, layer))
            return false;
        CollectNames(layer, names);
    }
    return true;
}

bool CheckChain(const CanvasTransfer &t, bool original, MergeSelection &selection)
{
    if (!CanvasMatches(t) || !SelectSources(t.sources, original) ||
        ReadMergeSelection(selection) != Result::Success)
        return false;
    std::vector<TransferLayer> layers;
    std::vector<std::wstring> names;
    if (!DescribeSelection(selection, layers) || layers != t.layers || !DescribeNames(selection, names) ||
        names != t.names)
        return false;
    if (!original)
        return true;
    std::set<uintptr_t> siblings;
    return selection.target.ptr == t.target && selection.parent.ptr == t.parent &&
           GetDirectChildPointers(selection.parent, siblings) && siblings == t.siblings;
}

// The writer sets the footer last. Wait for an exclusively readable, complete
// native file before sending the path to PAINT. No SQLite or recording edits.
bool CompleteClip(const std::filesystem::path &file)
{
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    struct Close
    {
        HANDLE file;
        ~Close()
        {
            CloseHandle(file);
        }
    } close{h};
    LARGE_INTEGER length{};
    unsigned char head[16]{}, tail[16]{};
    DWORD count = 0;
    if (!GetFileSizeEx(h, &length) || length.QuadPart < 96 || !ReadFile(h, head, 16, &count, nullptr) ||
        count != 16 || memcmp(head, "CSFCHUNK", 8) != 0)
        return false;
    uint64_t expected = 0;
    for (int i = 8; i < 16; ++i)
        expected = expected * 256 + head[i];
    LARGE_INTEGER offset{};
    offset.QuadPart = -16;
    return expected == uint64_t(length.QuadPart) && SetFilePointerEx(h, offset, nullptr, FILE_END) &&
           ReadFile(h, tail, 16, &count, nullptr) && count == 16 && memcmp(tail, "CHNKFoot", 8) == 0;
}

Result AutomaticMerge(MergeSelection &selection)
{
    namespace ui = ScratchCanvasUI;
    const HWND owner = reinterpret_cast<HWND>(CspData::GetNativeWindowHandle());
    CanvasTransfer t;
    t.root = LayerObject::GetCurrentRoot().ptr;
    t.document = LayerObject::GetUndoModel();
    t.sources = selection.sources;
    t.target = selection.target.ptr;
    t.parent = selection.parent.ptr;
    if (!t.document || !CspData::GetCurrentProjCanvasSize(&t.width, &t.height) ||
        !DescribeSelection(selection, t.layers) || !DescribeNames(selection, t.names) ||
        !GetDirectChildPointers(selection.parent, t.siblings))
        return Result::Unavailable;

    GUID id{};
    if (FAILED(CoCreateGuid(&id)))
        return Result::Unavailable;
    wchar_t guid[40]{};
    StringFromGUID2(id, guid, _countof(guid));
    auto dir = std::filesystem::temp_directory_path() / (std::wstring(L"PaintMerge-") + guid);
    if (!std::filesystem::create_directory(dir))
        return Result::ScratchFailed;
    const std::wstring stem = std::to_wstring(100000000ULL + id.Data1);
    auto file = dir / (stem + L".clip");
    struct TempCopy
    {
        std::filesystem::path dir, file;
        bool mayBeOpen = false;
        ~TempCopy()
        {
            if (!mayBeOpen)
            {
                std::error_code ec;
                std::filesystem::remove(file, ec);
                std::filesystem::remove(dir, ec);
            }
        }
    } copy{dir, file};
    auto original = [&] { return SameDocument(t); };
    if (!ui::SaveCopy(owner, file, original) ||
        !ui::Wait([&] { return !original() || (ui::CanEdit(owner) && CompleteClip(file)); }, 300000) ||
        !original())
        return Result::ScratchFailed;
    if (!ui::Open(owner, file, original))
        return Result::ScratchFailed;
    copy.mayBeOpen = true;
    if (!ui::Wait([&] { return !original() && ui::CanEdit(owner) && ui::ShowsDocument(owner, stem); }, 90000))
        return Result::ScratchFailed;
    const auto scratchRoot = LayerObject::GetCurrentRoot().ptr;
    const auto scratchDoc = LayerObject::GetUndoModel();
    auto scratch = [&] {
        return scratchRoot && scratchRoot != t.root && scratchDoc && scratchDoc != t.document &&
               LayerObject::GetCurrentRoot().ptr == scratchRoot && LayerObject::GetUndoModel() == scratchDoc;
    };
    if (!scratch())
        return Result::ScratchFailed;
    MergeSelection scratchSelection;
    LayerObject result;
    auto closeScratch = [&] {
        if (!scratch() || !ui::CloseScratch(owner, stem, scratch))
            return false;
        const bool closed = ui::Wait([&] { return !scratch() && ui::CanEdit(owner); }, 15000);
        if (closed && original())
            copy.mayBeOpen = false;
        return closed && original();
    };
    if (!CheckChain(t, false, scratchSelection))
    {
        closeScratch();
        return Result::ScratchFailed;
    }
    // Select all first so Deselect is enabled even in a file without a
    // selection. A partial selection must never crop the returned layer.
    if (!ui::Invoke(owner, ui::Command::SelectAll, scratch) ||
        !ui::Invoke(owner, ui::Command::Deselect, scratch) || !scratch())
    {
        closeScratch();
        return Result::ScratchFailed;
    }
    auto merged = MergeHere(scratchSelection, true, result);
    std::error_code traceError;
    auto traceDir = std::filesystem::temp_directory_path(traceError);
    std::ofstream trace;
    if (!traceError) trace.open(traceDir / "CSPMOD-layer-transfer.log");
    trace << "merge=" << int(merged) << " scratch=" << scratch()
          << " owner enabled=" << IsWindowEnabled(owner) << " ready=" << ui::CanEdit(owner) << std::endl;
    if (merged != Result::Success || !scratch())
    {
        closeScratch();
        return Result::ScratchFailed;
    }
    if (!AppSettings::GetApplyEffectLayersKeepOriginals() &&
        !RestoreResultNames(owner, scratchSelection.target.ptr, result.ptr, scratch))
    {
        closeScratch();
        return Result::RenameUnverified;
    }
    const auto before = GetClipboardSequenceNumber();
    std::vector<TransferLayer> shape;
    const bool ready = ui::Wait([&] { return !scratch() || ui::CanEdit(owner); }, 4000);
    const bool described = ready && scratch() && DescribeLayer(result, shape);
    const bool copied = described && ui::Invoke(owner, ui::Command::Copy, scratch);
    const bool changed = copied && ui::Wait([&] { return !scratch() || GetClipboardSequenceNumber() != before; }, 10000);
    trace << "ready=" << ready << " described=" << described << " copy=" << copied
          << " changed=" << changed << " clipboard owner=" << ClipboardFromPaint() << std::endl;
    if (!changed || !scratch() || !ClipboardFromPaint())
    {
        closeScratch();
        return Result::ScratchFailed;
    }
    const auto clipboard = GetClipboardSequenceNumber();
    if (!closeScratch())
        return Result::ReturnFailed;
    MergeSelection live;
    if (!original() || !CheckChain(t, true, live))
        return Result::ReturnFailed;
    std::vector<uintptr_t> backups{t.target};
    std::vector<HostUndoTransaction::LayerPresentationState> states;
    for (const auto &s : t.sources)
        backups.push_back(s.ptr);
    for (auto ptr : backups)
    {
        LayerObject l;
        if (!FindLayer(ptr, l))
            return Result::ReturnFailed;
        states.push_back({ptr, l.IsVisible(), l.IsLocked()});
    }
    LayerObject top;
    if (!FindLayer(t.sources.back().ptr, top))
        return Result::ReturnFailed;
    top.SetSelect();
    auto pasteReady = [&] {
        return original() && ClipboardFromPaint() && GetClipboardSequenceNumber() == clipboard &&
               LayerObject::GetCurrentLayer().ptr == top.ptr;
    };
    if (!ui::Invoke(owner, ui::Command::Paste, pasteReady))
        return Result::ReturnFailed;
    LayerObject placed;
    if (!ui::Wait(
            [&] {
                return !original() || FindCommittedResult(t.parent, t.siblings, shape.front().group, placed);
            },
            15000) ||
        !original() || !placed.CheckPtr())
        return Result::PasteUnverified;
    std::vector<TransferLayer> returned;
    std::set<uintptr_t> siblings;
    if (!DescribeLayer(placed, returned) || returned != shape || !AreAdjacent(placed.ptr, top.ptr) ||
        !FindLayer(t.parent, live.parent) || !GetDirectChildPointers(live.parent, siblings) ||
        !siblings.erase(placed.ptr) || siblings != t.siblings)
        return Result::PasteUnverified;
    if (!AppSettings::GetApplyEffectLayersKeepOriginals())
        return RemoveOriginals(t.parent, placed.ptr, backups);
    if (!HideAndLockLayers(backups))
    {
        for (const auto &saved : states)
        {
            LayerObject l;
            if (!FindLayer(saved.layerPtr, l))
                continue;
            l.SetLocked(false);
            l.SetVisibility(saved.visible);
            l.SetLocked(saved.locked);
        }
        return Result::PasteUnverified;
    }
    HostUndoTransaction::TrackPresentationRecovery(states, placed, live.parent);
    placed.SetSelect();
    RefreshHostWindow();
    return Result::Success;
}
} // namespace

bool ScriptAction_ApplyEffectLayers::HasTransfer()
{
    return busy;
}

ScriptAction_ApplyEffectLayers::Result ScriptAction_ApplyEffectLayers::Run(bool protectTimelapse)
{
    if (running.test_and_set())
        return Result::Cancelled;
    busy = true;
    struct Guard
    {
        ~Guard()
        {
            busy = false;
            running.clear();
        }
    } guard;
    if (!Available())
        return Result::Unavailable;
    try
    {
        MergeSelection selection;
        const auto checked = ReadMergeSelection(selection);
        if (checked != Result::Success)
            return checked;
        if (protectTimelapse)
            return AutomaticMerge(selection);
        LayerObject result;
        const auto merged = MergeHere(selection, false, result);
        if (merged != Result::Success || AppSettings::GetApplyEffectLayersKeepOriginals()) return merged;
        std::vector<uintptr_t> originals{selection.target.ptr};
        for (const auto& source : selection.sources) originals.push_back(source.ptr);
        return RemoveOriginals(selection.parent.ptr, result.ptr, originals);
    }
    catch (const std::exception &e)
    {
        SDL_Log("Apply Effects Layer: %s", e.what());
        return protectTimelapse ? Result::ScratchFailed : Result::OperationFailed;
    }
}
