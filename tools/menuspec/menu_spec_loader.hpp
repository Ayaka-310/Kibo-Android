// spec/menu.json -> kibo::MenuModel 的桌面桩用加载器（不参与 APK 构建）。
#pragma once

#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

#include "json.hpp"
#include "kibo/menu_ui.hpp"

namespace menuspec {

inline std::string OptionValue(const kibo::json::Value& v) {
  if (v.isString()) return v.str;
  if (v.isBool()) return v.b ? "true" : "false";
  if (v.isNumber()) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(std::llround(v.num)));
    return buf;
  }
  return "";
}

inline bool LoadModel(const std::string& text, kibo::MenuModel& model, std::string* err) {
  kibo::json::Value root;
  if (!kibo::json::Parse(text, &root, err)) return false;
  if (!root.isObject()) {
    *err = "root is not object";
    return false;
  }
  model.version = static_cast<int>(root.GetNum("version", 0));
  model.source = root.GetStr("source");

  const kibo::json::Value* pages = root.Get("pages");
  if (pages == nullptr || !pages->isArray()) {
    *err = "pages missing";
    return false;
  }
  for (const kibo::json::Value& pv : pages->arr) {
    if (!pv.isObject()) continue;
    kibo::Page page;
    page.id = pv.GetStr("id");
    page.label = pv.GetStr("label");

    const kibo::json::Value* tabs = pv.Get("tabs");
    if (tabs != nullptr && tabs->isArray()) {
      for (const kibo::json::Value& tv : tabs->arr) {
        if (!tv.isObject()) continue;
        kibo::Tab tab;
        tab.id = tv.GetStr("id");
        tab.label = tv.GetStr("label");

        const kibo::json::Value* sections = tv.Get("sections");
        if (sections != nullptr && sections->isArray()) {
          for (const kibo::json::Value& sv : sections->arr) {
            if (!sv.isObject()) continue;
            kibo::Section section;
            section.id = sv.GetStr("id");
            section.label = sv.GetStr("label");

            const kibo::json::Value* controls = sv.Get("controls");
            if (controls != nullptr && controls->isArray()) {
              for (const kibo::json::Value& cv : controls->arr) {
                if (!cv.isObject()) continue;
                kibo::Control c;
                c.id = cv.GetStr("id");
                c.type = cv.GetStr("type");
                c.label = cv.GetStr("label");
                c.unit = cv.GetStr("unit");
                c.source_ref = cv.GetStr("sourceRef");

                if (const kibo::json::Value* d = cv.Get("default")) {
                  if (d->isBool()) c.def_bool = d->b;
                  if (d->isNumber()) c.def_num = d->num;
                }
                const kibo::json::Value* mn = cv.Get("min");
                const kibo::json::Value* mx = cv.Get("max");
                const kibo::json::Value* st = cv.Get("step");
                if ((mn != nullptr && mn->isNumber()) || (mx != nullptr && mx->isNumber())) {
                  c.has_range = true;
                  c.min_v = (mn != nullptr && mn->isNumber()) ? mn->num : 0.0;
                  c.max_v = (mx != nullptr && mx->isNumber()) ? mx->num : 1.0;
                  c.step = (st != nullptr && st->isNumber()) ? st->num : 0.0;
                }
                if (const kibo::json::Value* opts = cv.Get("options")) {
                  if (opts->isArray()) {
                    for (const kibo::json::Value& ov : opts->arr) {
                      if (!ov.isObject()) continue;
                      const kibo::json::Value* value = ov.Get("value");
                      c.options.emplace_back(value != nullptr ? OptionValue(*value) : "",
                                            ov.GetStr("label"));
                    }
                  }
                }
                section.controls.push_back(std::move(c));
              }
            }
            tab.sections.push_back(std::move(section));
          }
        }
        page.tabs.push_back(std::move(tab));
      }
    }
    model.pages.push_back(std::move(page));
  }
  model.from_spec = true;
  return true;
}

}  // namespace menuspec
