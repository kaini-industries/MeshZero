// SPDX-License-Identifier: GPL-3.0-only
#include "ui/screens/editor.h"

#include <cstdlib>

namespace mz {

Field f_header(const std::string& label)
{
    Field f;
    f.type  = Field::Header;
    f.label = label;
    return f;
}

Field f_info(const std::string& label, std::function<std::string()> get_text)
{
    Field f;
    f.type     = Field::Info;
    f.label    = label;
    f.get_text = std::move(get_text);
    return f;
}

Field f_bool(const std::string& label, std::function<int64_t()> get, std::function<void(int64_t)> set,
             const std::string& help)
{
    Field f;
    f.type  = Field::Bool;
    f.label = label;
    f.get   = std::move(get);
    f.set   = std::move(set);
    f.help  = help;
    return f;
}

Field f_int(const std::string& label, std::function<int64_t()> get, std::function<void(int64_t)> set, int64_t min,
            int64_t max, const std::string& unit, const std::string& help)
{
    Field f;
    f.type  = Field::Int;
    f.label = label;
    f.get   = std::move(get);
    f.set   = std::move(set);
    f.min   = min;
    f.max   = max;
    f.unit  = unit;
    f.help  = help;
    return f;
}

Field f_enum(const std::string& label, std::function<int64_t()> get, std::function<void(int64_t)> set,
             std::vector<Opt> opts, const std::string& help)
{
    Field f;
    f.type  = Field::Enum;
    f.label = label;
    f.get   = std::move(get);
    f.set   = std::move(set);
    f.opts  = std::move(opts);
    f.help  = help;
    return f;
}

Field f_text(const std::string& label, std::function<std::string()> get,
             std::function<std::string(const std::string&)> set, size_t max_len, const std::string& help, bool secret)
{
    Field f;
    f.type     = Field::Text;
    f.label    = label;
    f.get_text = std::move(get);
    f.set_text = std::move(set);
    f.max_len  = max_len;
    f.help     = help;
    f.secret   = secret;
    return f;
}

Field f_action(const std::string& label, std::function<void()> run, const std::string& help, bool marks_dirty)
{
    Field f;
    f.type        = Field::Action;
    f.label       = label;
    f.run         = std::move(run);
    f.help        = help;
    f.marks_dirty = marks_dirty;
    return f;
}

namespace {

// Seven whole rows above, one line below for a note on the selected field.
constexpr int kHelpH = kContentH - 7 * ui::kRowH;

class EditorScreen : public Screen {
public:
    EditorScreen(App& a, std::string title, std::vector<Field> fields, std::function<void()> save, std::string saved_note,
                 EditorHooks hooks)
        : Screen(a), title_(std::move(title)), fields_(std::move(fields)), save_(std::move(save)),
          saved_note_(std::move(saved_note)), hooks_(std::move(hooks))
    {
        if (hooks_.source) source_seen_ = hooks_.source();
        list_ = std::make_unique<ui::ListView>(root, 0, 0, kContentW, kContentH - kHelpH);
        lv_obj_t* line = ui::box(root);
        lv_obj_set_pos(line, 0, kContentH - kHelpH);
        lv_obj_set_size(line, kContentW, 1);
        ui::set_bg(line, ui::c_bar());
        help_ = ui::label(root, "", ui::c_dim(), ui::font_small());
        lv_obj_set_pos(help_, 5, kContentH - kHelpH + 2);
        lv_obj_set_size(help_, kContentW - 10, kHelpH - 2);
        lv_label_set_long_mode(help_, LV_LABEL_LONG_WRAP);
    }

    std::string title() const override { return LV_SYMBOL_LEFT " " + title_ + (dirty_ ? "  (edited)" : ""); }
    std::string hint() const override
    {
        return dirty_ ? "Enter change   Esc save" : "Enter change   Esc back";
    }

    void refresh() override
    {
        follow_model();
        std::vector<ui::ListItem> items;
        for (const Field& f : fields_) {
            ui::ListItem it;
            it.text = f.label;
            switch (f.type) {
                case Field::Header:
                    it.header = true;
                    break;
                case Field::Bool: {
                    const bool on      = f.get() != 0;
                    it.right           = on ? "on" : "off";
                    it.has_right_color = true;
                    it.right_color     = on ? ui::c_accent() : ui::c_dim();
                    break;
                }
                case Field::Int:
                    it.right           = std::to_string(f.get()) + (f.unit.empty() ? "" : " " + f.unit);
                    it.has_right_color = true;
                    it.right_color     = ui::c_text();
                    break;
                case Field::Enum: {
                    const int64_t v = f.get();
                    it.right        = "(" + std::to_string(v) + ")";
                    for (const Opt& o : f.opts) {
                        if (o.value == v) it.right = o.label;
                    }
                    // Long option labels carry an explanation after two spaces.
                    const size_t cut = it.right.find("  ");
                    if (cut != std::string::npos) it.right = it.right.substr(0, cut);
                    it.has_right_color = true;
                    it.right_color     = ui::c_text();
                    break;
                }
                case Field::Text: {
                    const std::string v = f.get_text();
                    it.right            = v.empty() ? "(empty)" : f.secret ? "********" : ui::clean(v, true);
                    if (it.right.size() > 26) it.right = utf8_cut(it.right, 24) + "..";
                    it.has_right_color = true;
                    it.right_color     = v.empty() ? ui::c_dim() : ui::c_text();
                    break;
                }
                case Field::Action:
                    it.has_color = true;
                    it.color     = ui::c_accent();
                    it.right     = LV_SYMBOL_RIGHT;
                    break;
                case Field::Info:
                    it.has_color       = true;
                    it.color           = ui::c_dim();
                    it.right           = f.get_text ? ui::clean(f.get_text(), true) : "";
                    it.has_right_color = true;
                    it.right_color     = ui::c_text();
                    break;
            }
            items.push_back(std::move(it));
        }
        list_->set_items(items);
        const size_t i = static_cast<size_t>(list_->selected());
        ui::set_text(help_, i < fields_.size() ? fields_[i].help : "");
    }

    bool on_key(const Key& key) override
    {
        if (list_->handle_key(key)) return true;
        if (key.k == K::Esc) {
            if (!dirty_) return false;
            app.push(make_confirm(app, title_, "Save changes?",
                                  {"Save", "Discard", "Keep editing"}, [this](int choice) {
                                      if (choice == 0) {
                                          save_and_close();
                                      } else if (choice == 1) {
                                          app.pop();
                                      }
                                  }));
            return true;
        }
        if (key.k != K::Enter && !key.is_char(' ')) return key.k == K::Left || key.k == K::Right || key.k == K::Tab;
        const size_t i = static_cast<size_t>(list_->selected());
        if (i >= fields_.size()) return true;
        Field& f = fields_[i];
        switch (f.type) {
            case Field::Bool:
                f.set(f.get() ? 0 : 1);
                dirty_ = true;
                break;
            case Field::Enum: {
                std::vector<std::string> labels;
                int current = -1;
                for (size_t k = 0; k < f.opts.size(); ++k) {
                    labels.push_back(f.opts[k].label);
                    if (f.opts[k].value == f.get()) current = static_cast<int>(k);
                }
                app.push(make_picker(app, f.label, labels, current, [this, i](int choice) {
                    Field& field = fields_[i];
                    if (choice >= 0 && static_cast<size_t>(choice) < field.opts.size()) {
                        field.set(field.opts[static_cast<size_t>(choice)].value);
                        dirty_ = true;
                    }
                }));
                break;
            }
            case Field::Int: {
                std::string help = f.help;
                help += (help.empty() ? "" : "\n") + std::string("Range: ") + std::to_string(f.min) + "-" +
                        std::to_string(f.max) + (f.unit.empty() ? "" : " " + f.unit);
                app.push(make_input(
                    app, f.label, std::to_string(f.get()), 12, help,
                    [this, i](const std::string& text) {
                        Field& field = fields_[i];
                        char* end    = nullptr;
                        const long long v = strtoll(text.c_str(), &end, 10);
                        if (text.empty() || (end && *end) || v < field.min || v > field.max) {
                            app.toast("Enter a number from " + std::to_string(field.min) + " to " +
                                          std::to_string(field.max),
                                      true);
                            return false;
                        }
                        field.set(v);
                        dirty_ = true;
                        return true;
                    },
                    "-0123456789"));
                break;
            }
            case Field::Text:
                app.push(make_input(app, f.label, f.get_text(), f.max_len, f.help, [this, i](const std::string& text) {
                    const std::string error = fields_[i].set_text(text);
                    if (!error.empty()) {
                        app.toast(error, true);
                        return false;
                    }
                    dirty_ = true;
                    return true;
                }));
                break;
            case Field::Action:
                if (f.run) f.run();
                if (f.marks_dirty) dirty_ = true;
                break;
            default:
                break;
        }
        return true;
    }

private:
    static std::string utf8_cut(const std::string& s, size_t n)
    {
        if (s.size() <= n) return s;
        while (n > 0 && (static_cast<uint8_t>(s[n]) & 0xC0) == 0x80) --n;
        return s.substr(0, n);
    }

    // The settings can change while the page is open: another client saved
    // them, or the radio restarted with different ones. A page nobody has
    // edited simply shows the new values. An edited one keeps the user's work
    // and says so, because saving it now overwrites the other change.
    void follow_model()
    {
        if (!hooks_.source) return;
        std::string now = hooks_.source();
        if (now == source_seen_) return;
        source_seen_ = std::move(now);
        if (hooks_.own_change && *hooks_.own_change) {
            *hooks_.own_change = false;
        } else if (!dirty_) {
            if (hooks_.reload) hooks_.reload();
        } else {
            app.toast("Changed by another client", true);
        }
    }

    void save_and_close()
    {
        if (!mesh.ready()) {
            app.toast("Radio offline. Not saved.", true);
            return;
        }
        if (hooks_.check) {
            const std::string problem = hooks_.check();
            if (!problem.empty()) {
                app.toast(problem, true);
                return;
            }
        }
        if (save_) save_();
        dirty_ = false;
        app.toast(saved_note_.empty() ? "Saved" : saved_note_);
        app.pop();
    }

    std::string title_;
    std::vector<Field> fields_;
    std::function<void()> save_;
    std::string saved_note_;
    EditorHooks hooks_;
    std::string source_seen_;
    std::unique_ptr<ui::ListView> list_;
    lv_obj_t* help_ = nullptr;
    bool dirty_     = false;
};

}  // namespace

std::unique_ptr<Screen> make_editor(App& app, const std::string& title, std::vector<Field> fields,
                                    std::function<void()> save, const std::string& saved_note, EditorHooks hooks)
{
    return std::make_unique<EditorScreen>(app, title, std::move(fields), std::move(save), saved_note, std::move(hooks));
}

}  // namespace mz
