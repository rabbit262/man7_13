#ifndef XIAOZHI_ROBOT_BEHAVIOR_H
#define XIAOZHI_ROBOT_BEHAVIOR_H

#include <string>
#include <utility>
#include <vector>

#include "json.hpp"

bool robot_behavior_start();
void robot_behavior_update_session(const std::string& session_id);

bool robot_behavior_handle_blink_json(const nlohmann::json& msg);
bool robot_behavior_handle_expression_json(const nlohmann::json& msg);

void robot_behavior_submit_lip_pose(
    const std::vector<std::pair<unsigned char, unsigned short> >& servos,
    int move_time_ms);
void robot_behavior_release_lip(int return_time_ms);

bool robot_behavior_run_self_tests();

#endif
