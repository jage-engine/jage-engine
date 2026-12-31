JAGE_TEST(panels, adding_a_key_in_an_outer_gap_uses_the_track_endpoint) {
    for (const float time : {0.25f, 0.75f}) {
        vg::PortValue value;
        value.form = vg::ValueForm::Curve;
        value.curve = {{time, 2.0f}};
        jage::ui::Document doc;
        jage::editor::build_key_editor(doc.root(), "curve", value, false, [&](const vg::PortValue& edited) { value = edited; });
        auto* add = doc.root().find("curve-add");
        JAGE_CHECK(add && add->on_click && add->enabled());
        if (!add || !add->on_click) return;
        add->on_click(*add);
        JAGE_CHECK(value.curve.size() == 2);
        if (value.curve.size() != 2) return;
        JAGE_CHECK(value.curve.front().time == (time < 0.5f ? time : 0.0f));
        JAGE_CHECK(value.curve.back().time == (time < 0.5f ? 1.0f : time));
    }
}

JAGE_TEST(panels, module_curve_repeated_add_stops_at_six_keys_before_rebuild) {
    vg::PortValue value;
    value.form = vg::ValueForm::Curve;
    value.curve = {{0, 0}, {0.25f, 1}, {0.5f, 2}, {0.75f, 3}, {1, 4}};
    jage::ui::Document doc;
    int edits = 0;
    jage::editor::build_key_editor(doc.root(), "module", value, true, [&](const vg::PortValue& edited) {
        ++edits;
        JAGE_CHECK(edited.curve.size() == jage::vfx::kCurveKeys);
    });
    auto* add = doc.root().find("module-add");
    JAGE_CHECK(add && add->on_click && add->enabled());
    if (!add || !add->on_click) return;
    add->on_click(*add);
    add->on_click(*add);
    JAGE_CHECK(edits == 1);
}

JAGE_TEST(panels, gradient_repeated_add_limits_color_and_alpha_independently) {
    vg::PortValue value;
    value.form = vg::ValueForm::Gradient;
    value.gradient.colors.resize(jage::vfx::kGradientKeys - 1);
    value.gradient.alphas.resize(jage::vfx::kGradientKeys - 1);
    jage::ui::Document doc;
    int edits = 0;
    jage::editor::build_key_editor(doc.root(), "tint", value, false, [&](const vg::PortValue& edited) {
        ++edits;
        value = edited;
    });
    for (const auto* id : {"tint-add", "tint-alpha-add"}) {
        auto* add = doc.root().find(id);
        JAGE_CHECK(add && add->on_click && add->enabled());
        if (!add || !add->on_click) return;
        add->on_click(*add);
        add->on_click(*add);
    }
    JAGE_CHECK(edits == 2 && value.gradient.colors.size() == jage::vfx::kGradientKeys &&
               value.gradient.alphas.size() == jage::vfx::kGradientKeys);
}

JAGE_TEST(panels, stale_curve_rows_ignore_changes_and_removals_after_keys_shift) {
    vg::PortValue value;
    value.form = vg::ValueForm::Curve;
    value.curve = {{0, 0}, {0.5f, 1}, {1, 2}};
    jage::ui::Document doc;
    int edits = 0;
    jage::editor::build_key_editor(doc.root(), "curve", value, false, [&](const vg::PortValue& edited) {
        ++edits;
        value = edited;
    });
    auto* remove = doc.root().find("curve-1-remove");
    auto* shifted = doc.root().find("curve-1-Value");
    auto* last = doc.root().find("curve-2-Time");
    JAGE_CHECK(remove && remove->on_click && shifted && shifted->on_change && last && last->on_change);
    if (!remove || !remove->on_click || !shifted || !shifted->on_change || !last || !last->on_change) return;
    remove->on_click(*remove);
    shifted->set_text("3");
    shifted->on_change(*shifted);
    remove->on_click(*remove);
    JAGE_CHECK(edits == 1 && value.curve.size() == 2 && value.curve.back().value == 2);
    if (edits != 1) return;
    last->set_text("0.75");
    last->on_change(*last);
    JAGE_CHECK(edits == 1);
}

JAGE_TEST(panels, inserting_a_key_cancels_the_drag_before_indices_shift) {
    vg::PortValue value;
    value.form = vg::ValueForm::Curve;
    value.curve = {{0, 0}, {1, 1}};
    jage::ui::Document doc;
    int edits = 0;
    jage::editor::build_key_editor(doc.root(), "curve", value, false, [&](const vg::PortValue& edited) {
        ++edits;
        value = edited;
    });
    auto* plot = doc.root().find("curve-plot");
    auto* add = doc.root().find("curve-add");
    JAGE_CHECK(plot && plot->on_pointer && add && add->on_click);
    if (!plot || !plot->on_pointer || !add || !add->on_click) return;
    plot->box().world = {0, 0, 116, 118};
    plot->on_pointer(*plot, {"down", 108, 9, 1});
    plot->on_pointer(*plot, {"move", 83, 34, 1});
    add->on_click(*add);
    plot->on_pointer(*plot, {"up", 83, 34, 1});
    JAGE_CHECK(edits == 1 && value.curve.size() == 3 && value.curve[1].time == 0.5f &&
               value.curve.back().time == 1 && value.curve.back().value == 1);
}
