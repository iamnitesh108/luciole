#pragma once

#include "fs/disk_usage.h"
#include "render/scene/tooltip_content.h"
#include "ui/controls/disk_usage_layout.h"
#include "ui/controls/flex.h"
#include "ui/signal.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

class InputArea;
class Label;
class RectNode;

namespace luciole {
  enum class DiskUsageChartMode : std::uint8_t { Treemap, Sunburst };

  class DiskUsageChart final : public Flex {
  public:
    struct Callbacks {
      std::function<void(std::optional<std::uint32_t>)> onHover;
      std::function<void(std::uint32_t)> onSelect;
      std::function<void(std::uint32_t)> onDrillDown;
      std::function<void()> onNavigateUp;
      std::function<void(std::uint32_t, float sceneX, float sceneY)> onContextMenu;
      std::function<void()> onClearSelection;
    };

    explicit DiskUsageChart(Callbacks callbacks);
    ~DiskUsageChart() override;

    void setMode(DiskUsageChartMode mode);
    DiskUsageChartMode mode() const noexcept { return m_mode; }

    void setTree(std::shared_ptr<const DiskUsageTree> tree, std::uint32_t rootIndex);
    void setSelectedNode(std::optional<std::uint32_t> nodeIndex);
    void setHoveredNode(std::optional<std::uint32_t> nodeIndex);

  private:
    class SunburstNode;

    void doArrange(Renderer& renderer, const LayoutRect& rect) override;
    void doLayout(Renderer& renderer) override;
    void layoutContent(Renderer& renderer);
    void rebuildGeometry();
    void rebuildTreemapNodes();
    void updateHighlights();
    void positionSelectionRing();
    bool isWithin(std::uint32_t node, std::uint32_t ancestor) const;
    void handleMotion(float localX, float localY);
    void handleClick(float localX, float localY, float sceneX, float sceneY, std::uint32_t button);

    Callbacks m_callbacks;
    DiskUsageChartMode m_mode = DiskUsageChartMode::Treemap;
    std::shared_ptr<const DiskUsageTree> m_tree;
    std::uint32_t m_rootIndex = 0;
    std::optional<std::uint32_t> m_selectedNode;
    std::optional<std::uint32_t> m_hoveredNode;
    std::optional<std::size_t> m_hoveredRect;

    std::vector<TreemapRect> m_treemapRects;
    SunburstLayout m_sunburstLayout;
    float m_laidOutWidth = 0.0F;
    float m_laidOutHeight = 0.0F;
    bool m_geometryDirty = true;

    Node* m_treemapLayer = nullptr;
    struct TileLabels {
      Label* name = nullptr;
      Label* size = nullptr;
    };
    std::vector<RectNode*> m_tileNodes;
    std::vector<TileLabels> m_tileLabels;
    RectNode* m_selectionRing = nullptr;
    SunburstNode* m_sunburstNode = nullptr;
    Flex* m_hubOverlay = nullptr;
    Label* m_hubSize = nullptr;
    Label* m_hubName = nullptr;
    InputArea* m_input = nullptr;
    Signal<>::ScopedConnection m_paletteConn;
  };
} // namespace luciole
