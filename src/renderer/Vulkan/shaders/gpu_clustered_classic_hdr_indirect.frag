#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_control_flow_attributes : require
#extension GL_KHR_shader_subgroup_arithmetic : enable
#define VK_HDR_DOMAIN_MRT 1
#define VK_CLUSTERED_INDIRECT 1

#include "clustered_interaction_classic_body.glsl"
