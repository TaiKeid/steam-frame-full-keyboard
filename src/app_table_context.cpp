#include "framekeyboard/app.hpp"
#include "chinese_model.hpp"

namespace framekeyboard {
bool App::private_conversion_press() const {
    return replay_private_conversion_ ||
           (cjk_ && (cjk_->syllables() || cjk_->phonetic_keys()) && !learning_allowed());
}
bool App::private_conversion_pending() const {
    // Before replay, keep the first waiting press's original policy. Once
    // popped it owns the policy through requeue and any release-to-type tap.
    return replay_private_conversion_ || (key_flick_ && key_flick_->private_conversion) ||
           (swipe_track_ && !swipe_track_->swiping && swipe_track_->private_conversion) ||
           (pending_tap_ &&
            std::visit([](const auto& tap) { return tap.private_conversion; }, *pending_tap_)) ||
           (!replaying_input_ && !held_input_.empty() && held_input_.front().private_conversion);
}
void App::sync_chinese_rank_cache(bool interactive, CjkComposer::NumberedRow* previous_row) {
    if (profile_cjk_ && (profile_cjk_->syllables() || profile_cjk_->phonetic_keys())) {
        // Pause before retiring field policy, resume only after checking
        // the current target. Visibility alone does not change learning scope.
        if (!interactive) {
            profile_cjk_->set_rank_cache_enabled(false, true);
        }
        const bool allowed = cjk_ && learning_allowed() && !private_conversion_pending();
        const bool external = allowed && !preview_input() && !local_text() && text_output_ == &output_;
        std::string scope;
        if (external && profile_cjk_->traditional_phonetic()) {
            const auto focus = focused_app();
            // Window IDs and display names are neither stable nor suitable learning keys.
            if (focus.app && app_identity_valid(*focus.app) &&
                focus.app->kind != AppIdentity::Kind::Stream) {
                scope = std::to_string(static_cast<int>(focus.app->kind)) + ":" + focus.app->id;
            }
        }
        // Simplified has one global store, but the same field privacy rules.
        if (profile_cjk_->set_personalization(scope, external, previous_row)) {
            candidates_.cancel();
            candidate_list_ = false;
            dirty = true;
        }
        if (interactive) {
            profile_cjk_->set_rank_cache_enabled(allowed);
        }
        if (profile_cjk_->phonetic_keys()) {
            const unsigned speculation = !interactive || !allowed ? 0 : table_context_allowed() ? 1 : 2;
            profile_cjk_->set_speculation_mode(speculation);
        }
    }
}
void App::select_field_composer() {
    cjk_ = hint_private() ? nullptr : profile_cjk_.get();
    sync_chinese_rank_cache(interaction_active_);
    if (cjk_ && options_.background_chinese) {
        cjk_->enable_background_ranking();
    }
}
bool App::table_context_allowed() const {
    return cjk_ && cjk_->table_context_enabled() && text_output_ == &output_ && !dictation_open_ &&
           learning_allowed() && !private_conversion_pending() &&
           (host_.context.has_value() || output_.focused_window() != 0);
}
void App::clear_table_context() {
    const bool active = table_context_.active();
    table_context_.set_limit(cjk_ && cjk_->engine() == "models" ? ChineseModel::context_limit : 2);
    table_context_.clear(DeliveredContext::snapshot(output_));
    table_context_focus_ = output_.focus();
    if (cjk_ && cjk_->table_context_enabled()) {
        candidates_.cancel(); // End existing captures, but keep every presented label fixed.
        cjk_->clear_table_context();
        if (active) {
            sync_candidates();
            dirty = true;
        }
    }
}
void App::observe_table_context(CjkComposer::NumberedRow* previous_row) {
    // Desktop terminal detection can change without a shell field-hint event.
    sync_chinese_rank_cache(interaction_active_, previous_row);
    if (!table_context_allowed()) {
        if (table_context_.active()) {
            clear_table_context();
        }
        return;
    }
    if (table_context_focus_ != output_.focus()) {
        clear_table_context();
    }
    table_context_.set_limit(cjk_->engine() == "models" ? ChineseModel::context_limit : 2);
    const auto before = table_context_.text();
    const auto generation = table_context_.generation();
    table_context_.observe(DeliveredContext::snapshot(output_));
    if (generation != table_context_.generation()) {
        candidates_.cancel();
        cjk_->clear_table_context();
    }
    if (before != table_context_.text()) {
        if (table_context_.text().empty()) {
            candidates_.cancel();
            cjk_->clear_table_context();
            sync_candidates();
            dirty = true;
        } else {
            // Receipt only: the next code lookup uses this context. Never move
            // a visible menu, especially underneath a candidate press, from tick.
            cjk_->set_table_context(table_context_.text());
        }
    }
}
std::optional<App::TableDelivery> App::begin_table_delivery() {
    observe_table_context();
    if (!table_context_allowed()) {
        return {};
    }
    return TableDelivery{table_context_.begin(DeliveredContext::snapshot(output_)), output_.focus(),
                         host_.context, cjk_};
}
void App::finish_table_delivery(const std::optional<TableDelivery>& ticket, const std::string& text) {
    if (!ticket || ticket->receipt.generation != table_context_.generation()) {
        return;
    }
    if (!table_context_allowed() || ticket->destination != output_.focus() ||
        ticket->field != host_.context || ticket->composer != cjk_) {
        clear_table_context(); // Never assign an old-target acknowledgement to a new scope.
        return;
    }
    table_context_.set_limit(cjk_->engine() == "models" ? ChineseModel::context_limit : 2);
    const auto before = table_context_.text();
    table_context_.admitted(ticket->receipt, DeliveredContext::snapshot(output_), text);
    if (before != table_context_.text()) {
        if (table_context_.text().empty()) {
            candidates_.cancel();
            cjk_->clear_table_context();
            sync_candidates();
            dirty = true;
        } else {
            cjk_->set_table_context(table_context_.text());
        }
    }
}
} // namespace framekeyboard
