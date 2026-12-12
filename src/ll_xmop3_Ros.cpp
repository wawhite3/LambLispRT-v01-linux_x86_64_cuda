// Copyright 2026 by Frobenius Norm LLC 2026-11-30
/*! @file ll_xmop3_Ros.cpp
    @brief ROS 2 support: a LambLisp program as a ROS 2 node, with nothing linked.

    LambLisp includes no ROS header and links no ROS library.  The first `ros-` call opens the ROS 2
    installation that the environment has sourced (`source /opt/ros/<distro>/setup.bash`) and finds
    the functions it needs by name.  Without ROS, LambLisp builds and runs exactly as before, and a
    `ros-` call raises an error saying what to source.

    Supported distributions: Humble and Jazzy.  ROS does not keep its structures identical between
    distributions, so the sizes and offsets this file relies on come from a table measured against
    each distribution's own headers (`ll_xmop3_Ros_layout.h`).  An unlisted distribution is refused.

    Message types are found at run time from their name (`"sensor_msgs/msg/Image"`), using the
    description every ROS package installs for its types, so any installed type works and nothing
    is generated.

    This file never calls Scheme.  It returns what has arrived as data, and `Ros.scm` runs the
    program's callbacks.  The Scheme procedures documented in the manual are defined in `Ros.scm`
    on top of the `%ros-` primitives here.
*/
#if defined(__linux__) && LL_POSIX && !defined(__EMSCRIPTEN__) && !defined(__wasi__)

#include "LambLisp.h"
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <unordered_map>
#include "ll_xmop3_Ros_layout.h"

// =============================================================================================
// The ROS functions used, opened at run time.  Arguments that are ROS structs are passed as
// untyped pointers; the two structs passed or returned BY VALUE are declared exactly.
// =============================================================================================
struct LLRosAlloc { void *f[5]; };                          //!< rcutils_allocator_t: 5 pointers (size checked)
struct LLRosErr   { char str[1024]; };                      //!< rcutils_error_string_t (size checked)
struct LLRosBig   { alignas(16) unsigned char b[512]; };    //!< any options struct, returned through memory
typedef int LLRet;

struct LLRosApi {
  LLRosAlloc (*get_default_allocator)();
  bool       (*error_is_set)();
  LLRosErr   (*get_error_string)();
  void       (*reset_error)();
  LLRet (*system_time_now)(long long *);
  LLRet (*string_array_fini)(void *);
  LLRet (*init_options_init)(void *, LLRosAlloc);
  LLRet (*init_options_set_domain_id)(void *, size_t);
  LLRet (*init_options_fini)(void *);
  LLRet (*init)(int, const char *const *, const void *, void *);
  LLRet (*shutdown)(void *);
  LLRet (*context_fini)(void *);
  LLRosBig (*node_get_default_options)();
  LLRet (*node_init)(void *, const char *, const char *, void *, const void *);
  LLRet (*node_fini)(void *);
  LLRosBig (*publisher_get_default_options)();
  LLRet (*publisher_init)(void *, const void *, const void *, const char *, const void *);
  LLRet (*publisher_fini)(void *, void *);
  LLRet (*publish)(const void *, const void *, void *);
  LLRet (*publisher_get_subscription_count)(const void *, size_t *);
  LLRosBig (*subscription_get_default_options)();
  LLRet (*subscription_init)(void *, const void *, const void *, const char *, const void *);
  LLRet (*subscription_fini)(void *, void *);
  LLRet (*take)(const void *, void *, void *, void *);
  LLRet (*subscription_get_publisher_count)(const void *, size_t *);
  LLRosBig (*service_get_default_options)();
  LLRet (*service_init)(void *, const void *, const void *, const char *, const void *);
  LLRet (*service_fini)(void *, void *);
  LLRet (*take_request)(const void *, void *, void *);
  LLRet (*send_response)(const void *, void *, void *);
  LLRosBig (*client_get_default_options)();
  LLRet (*client_init)(void *, const void *, const void *, const char *, const void *);
  LLRet (*client_fini)(void *, void *);
  LLRet (*send_request)(const void *, const void *, long long *);
  LLRet (*take_response)(const void *, void *, void *);
  LLRet (*service_server_is_available)(const void *, const void *, bool *);
  LLRet (*wait_set_init)(void *, size_t, size_t, size_t, size_t, size_t, size_t, void *, LLRosAlloc);
  LLRet (*wait_set_fini)(void *);
  LLRet (*wait_set_clear)(void *);
  LLRet (*wait_set_resize)(void *, size_t, size_t, size_t, size_t, size_t, size_t);
  LLRet (*wait_set_add_subscription)(void *, const void *, size_t *);
  LLRet (*wait_set_add_client)(void *, const void *, size_t *);
  LLRet (*wait_set_add_service)(void *, const void *, size_t *);
  LLRet (*wait_set_add_event)(void *, const void *, size_t *);
  LLRet (*wait)(void *, long long);
  LLRet (*subscription_event_init)(void *, const void *, int);
  LLRet (*publisher_event_init)(void *, const void *, int);
  LLRet (*take_event)(const void *, void *);
  LLRet (*event_fini)(void *);
  LLRet (*get_topic_names_and_types)(const void *, LLRosAlloc *, bool, void *);
  LLRet (*get_service_names_and_types)(const void *, LLRosAlloc *, void *);
  LLRet (*names_and_types_fini)(void *);
  LLRet (*get_node_names)(const void *, LLRosAlloc, void *, void *);
  bool  (*string_assign)(void *, const char *);
};

//! The measured layout, read out of the table for the running distro.  Every key here must be
//! present in the table, or loading refuses and names the key.
struct LLRosLayout {
  long long alloc_sz, err_sz, init_opts_sz, context_sz, node_sz, node_opts_sz;
  long long pub_sz, pub_opts_sz, pub_qos, sub_sz, sub_opts_sz, sub_qos, srv_sz, srv_opts_sz, srv_qos;
  long long cli_sz, cli_opts_sz, cli_qos, event_sz, msginfo_sz, ws_sz, ws_subs, ws_clients, ws_services, ws_events;
  long long reqid_sz, reqid_seq, sarr_sz, sarr_size, sarr_data, nat_sz, nat_names, nat_types;
  long long qstat_sz, qstat_total, qstat_change, qstat_kind;
  long long qos_sz, q_history, q_depth, q_reliability, q_durability, q_deadline, q_lifespan, q_liveliness, q_lease, q_avoid;
  long long time_sz, time_sec, time_nsec;
  long long ts_data, mm_sz, mm_ns, mm_name, mm_count, mm_size, mm_members, mm_init, mm_fini;
  long long mb_sz, mb_name, mb_type, mb_strbound, mb_members, mb_is_array, mb_array_size, mb_is_bound, mb_offset;
  long long mb_size_fn, mb_get_const_fn, mb_get_fn, mb_resize_fn, sm_request, sm_response;
  long long str_sz, str_data, str_size;
  long long ret_ok, ret_timeout, ret_sub_take_failed, ret_client_take_failed, ret_service_take_failed, ret_event_take_failed;
  long long init_all, hist_keep_last, hist_keep_all, rel_reliable, rel_best_effort, dur_transient_local, dur_volatile;
  long long ev_sub_qos, ev_pub_qos;
  long long pol_reliability, pol_durability, pol_deadline, pol_liveliness, pol_history, pol_depth, pol_lifespan;
  long long t_float, t_double, t_long_double, t_char, t_wchar, t_boolean, t_octet, t_uint8, t_int8, t_uint16, t_int16;
  long long t_uint32, t_int32, t_uint64, t_int64, t_string, t_wstring, t_message;
};

static const struct { const char *key; long long LLRosLayout::*field; } ll_ros_keys[] = {
  {"size.rcutils_allocator_t", &LLRosLayout::alloc_sz}, {"size.rcutils_error_string_t", &LLRosLayout::err_sz},
  {"size.rcl_init_options_t", &LLRosLayout::init_opts_sz}, {"size.rcl_context_t", &LLRosLayout::context_sz},
  {"size.rcl_node_t", &LLRosLayout::node_sz}, {"size.rcl_node_options_t", &LLRosLayout::node_opts_sz},
  {"size.rcl_publisher_t", &LLRosLayout::pub_sz}, {"size.rcl_publisher_options_t", &LLRosLayout::pub_opts_sz},
  {"off.rcl_publisher_options_t.qos", &LLRosLayout::pub_qos},
  {"size.rcl_subscription_t", &LLRosLayout::sub_sz}, {"size.rcl_subscription_options_t", &LLRosLayout::sub_opts_sz},
  {"off.rcl_subscription_options_t.qos", &LLRosLayout::sub_qos},
  {"size.rcl_service_t", &LLRosLayout::srv_sz}, {"size.rcl_service_options_t", &LLRosLayout::srv_opts_sz},
  {"off.rcl_service_options_t.qos", &LLRosLayout::srv_qos},
  {"size.rcl_client_t", &LLRosLayout::cli_sz}, {"size.rcl_client_options_t", &LLRosLayout::cli_opts_sz},
  {"off.rcl_client_options_t.qos", &LLRosLayout::cli_qos},
  {"size.rcl_event_t", &LLRosLayout::event_sz}, {"size.rmw_message_info_t", &LLRosLayout::msginfo_sz},
  {"size.rcl_wait_set_t", &LLRosLayout::ws_sz}, {"off.rcl_wait_set_t.subscriptions", &LLRosLayout::ws_subs},
  {"off.rcl_wait_set_t.clients", &LLRosLayout::ws_clients}, {"off.rcl_wait_set_t.services", &LLRosLayout::ws_services},
  {"off.rcl_wait_set_t.events", &LLRosLayout::ws_events},
  {"size.rmw_request_id_t", &LLRosLayout::reqid_sz}, {"off.rmw_request_id_t.sequence_number", &LLRosLayout::reqid_seq},
  {"size.rcutils_string_array_t", &LLRosLayout::sarr_sz}, {"off.rcutils_string_array_t.size", &LLRosLayout::sarr_size},
  {"off.rcutils_string_array_t.data", &LLRosLayout::sarr_data},
  {"size.rcl_names_and_types_t", &LLRosLayout::nat_sz}, {"off.rcl_names_and_types_t.names", &LLRosLayout::nat_names},
  {"off.rcl_names_and_types_t.types", &LLRosLayout::nat_types},
  {"size.rmw_qos_incompatible_event_status_t", &LLRosLayout::qstat_sz},
  {"off.rmw_qos_incompatible_event_status_t.total_count", &LLRosLayout::qstat_total},
  {"off.rmw_qos_incompatible_event_status_t.total_count_change", &LLRosLayout::qstat_change},
  {"off.rmw_qos_incompatible_event_status_t.last_policy_kind", &LLRosLayout::qstat_kind},
  {"size.rmw_qos_profile_t", &LLRosLayout::qos_sz}, {"off.rmw_qos_profile_t.history", &LLRosLayout::q_history},
  {"off.rmw_qos_profile_t.depth", &LLRosLayout::q_depth}, {"off.rmw_qos_profile_t.reliability", &LLRosLayout::q_reliability},
  {"off.rmw_qos_profile_t.durability", &LLRosLayout::q_durability}, {"off.rmw_qos_profile_t.deadline", &LLRosLayout::q_deadline},
  {"off.rmw_qos_profile_t.lifespan", &LLRosLayout::q_lifespan}, {"off.rmw_qos_profile_t.liveliness", &LLRosLayout::q_liveliness},
  {"off.rmw_qos_profile_t.liveliness_lease_duration", &LLRosLayout::q_lease},
  {"off.rmw_qos_profile_t.avoid_ros_namespace_conventions", &LLRosLayout::q_avoid},
  {"size.rmw_time_t", &LLRosLayout::time_sz}, {"off.rmw_time_t.sec", &LLRosLayout::time_sec}, {"off.rmw_time_t.nsec", &LLRosLayout::time_nsec},
  {"off.rosidl_message_type_support_t.data", &LLRosLayout::ts_data},
  {"size.MM", &LLRosLayout::mm_sz}, {"off.MM.message_namespace_", &LLRosLayout::mm_ns}, {"off.MM.message_name_", &LLRosLayout::mm_name},
  {"off.MM.member_count_", &LLRosLayout::mm_count}, {"off.MM.size_of_", &LLRosLayout::mm_size}, {"off.MM.members_", &LLRosLayout::mm_members},
  {"off.MM.init_function", &LLRosLayout::mm_init}, {"off.MM.fini_function", &LLRosLayout::mm_fini},
  {"size.MB", &LLRosLayout::mb_sz}, {"off.MB.name_", &LLRosLayout::mb_name}, {"off.MB.type_id_", &LLRosLayout::mb_type},
  {"off.MB.string_upper_bound_", &LLRosLayout::mb_strbound}, {"off.MB.members_", &LLRosLayout::mb_members},
  {"off.MB.is_array_", &LLRosLayout::mb_is_array}, {"off.MB.array_size_", &LLRosLayout::mb_array_size},
  {"off.MB.is_upper_bound_", &LLRosLayout::mb_is_bound}, {"off.MB.offset_", &LLRosLayout::mb_offset},
  {"off.MB.size_function", &LLRosLayout::mb_size_fn}, {"off.MB.get_const_function", &LLRosLayout::mb_get_const_fn},
  {"off.MB.get_function", &LLRosLayout::mb_get_fn}, {"off.MB.resize_function", &LLRosLayout::mb_resize_fn},
  {"off.SM.request_members_", &LLRosLayout::sm_request}, {"off.SM.response_members_", &LLRosLayout::sm_response},
  {"size.rosidl_runtime_c__String", &LLRosLayout::str_sz}, {"off.rosidl_runtime_c__String.data", &LLRosLayout::str_data},
  {"off.rosidl_runtime_c__String.size", &LLRosLayout::str_size},
  {"enum.ret.ok", &LLRosLayout::ret_ok}, {"enum.ret.timeout", &LLRosLayout::ret_timeout},
  {"enum.ret.sub_take_failed", &LLRosLayout::ret_sub_take_failed}, {"enum.ret.client_take_failed", &LLRosLayout::ret_client_take_failed},
  {"enum.ret.service_take_failed", &LLRosLayout::ret_service_take_failed}, {"enum.ret.event_take_failed", &LLRosLayout::ret_event_take_failed},
  {"enum.init.all", &LLRosLayout::init_all},
  {"enum.history.keep_last", &LLRosLayout::hist_keep_last}, {"enum.history.keep_all", &LLRosLayout::hist_keep_all},
  {"enum.reliability.reliable", &LLRosLayout::rel_reliable}, {"enum.reliability.best_effort", &LLRosLayout::rel_best_effort},
  {"enum.durability.transient_local", &LLRosLayout::dur_transient_local}, {"enum.durability.volatile", &LLRosLayout::dur_volatile},
  {"enum.event.sub_incompatible_qos", &LLRosLayout::ev_sub_qos}, {"enum.event.pub_incompatible_qos", &LLRosLayout::ev_pub_qos},
  {"enum.policy.reliability", &LLRosLayout::pol_reliability}, {"enum.policy.durability", &LLRosLayout::pol_durability},
  {"enum.policy.deadline", &LLRosLayout::pol_deadline}, {"enum.policy.liveliness", &LLRosLayout::pol_liveliness},
  {"enum.policy.history", &LLRosLayout::pol_history}, {"enum.policy.depth", &LLRosLayout::pol_depth},
  {"enum.policy.lifespan", &LLRosLayout::pol_lifespan},
  {"enum.type.float", &LLRosLayout::t_float}, {"enum.type.double", &LLRosLayout::t_double},
  {"enum.type.long_double", &LLRosLayout::t_long_double}, {"enum.type.char", &LLRosLayout::t_char},
  {"enum.type.wchar", &LLRosLayout::t_wchar}, {"enum.type.boolean", &LLRosLayout::t_boolean},
  {"enum.type.octet", &LLRosLayout::t_octet}, {"enum.type.uint8", &LLRosLayout::t_uint8}, {"enum.type.int8", &LLRosLayout::t_int8},
  {"enum.type.uint16", &LLRosLayout::t_uint16}, {"enum.type.int16", &LLRosLayout::t_int16},
  {"enum.type.uint32", &LLRosLayout::t_uint32}, {"enum.type.int32", &LLRosLayout::t_int32},
  {"enum.type.uint64", &LLRosLayout::t_uint64}, {"enum.type.int64", &LLRosLayout::t_int64},
  {"enum.type.string", &LLRosLayout::t_string}, {"enum.type.wstring", &LLRosLayout::t_wstring},
  {"enum.type.message", &LLRosLayout::t_message},
};

static LLRosApi    R;
static LLRosLayout L;
static bool        ll_ros_tried = false, ll_ros_ok = false;
static std::string ll_ros_why;               //!< why ROS could not be loaded, for the error and (ros-available?)
static std::string ll_ros_distro;

static void *ll_ros_open(const char *lib)
{
  void *h = dlopen(lib, RTLD_NOW | RTLD_GLOBAL);
  if (!h && !ll_ros_distro.empty()) {
    std::string p = "/opt/ros/" + ll_ros_distro + "/lib/" + lib;
    h = dlopen(p.c_str(), RTLD_NOW | RTLD_GLOBAL);
  }
  if (!h && ll_ros_why.empty()) ll_ros_why = std::string("ROS 2 not found: cannot open ") + lib + " -- source /opt/ros/<distro>/setup.bash before starting LambLisp";
  return h;
}

//! Open ROS once.  Returns false with ll_ros_why set; never raises.
static bool ll_ros_load()
{
  if (ll_ros_tried) return ll_ros_ok;
  ll_ros_tried = true;
  const char *d = getenv("ROS_DISTRO");
  if (!d || !*d) { ll_ros_why = "ROS 2 not found: ROS_DISTRO is unset -- source /opt/ros/<distro>/setup.bash before starting LambLisp"; return false; }
  ll_ros_distro = d;
  const LLRosKV *tab = nullptr;
  if (ll_ros_distro == "humble") tab = ll_ros_layout_humble;
  else if (ll_ros_distro == "jazzy") tab = ll_ros_layout_jazzy;
  else { ll_ros_why = "ROS 2 distro '" + ll_ros_distro + "' is not supported (humble, jazzy)"; return false; }
  for (const auto &k : ll_ros_keys) {
    const LLRosKV *e = tab;
    while (e->key && strcmp(e->key, k.key) != 0) e++;
    if (!e->key) { ll_ros_why = std::string("ROS 2 layout table for ") + d + " has no " + k.key; return false; }
    L.*(k.field) = e->value;
  }
  if (L.alloc_sz != (long long) sizeof(LLRosAlloc) || L.err_sz != (long long) sizeof(LLRosErr)) { ll_ros_why = "ROS 2 allocator or error-string size differs from this build"; return false; }
  const long long big[] = { L.node_opts_sz, L.pub_opts_sz, L.sub_opts_sz, L.srv_opts_sz, L.cli_opts_sz };
  for (long long b : big) if (b <= 16 || b > (long long) sizeof(LLRosBig)) { ll_ros_why = "ROS 2 options struct size outside what this build can hold"; return false; }

  void *ru = ll_ros_open("librcutils.so"), *rl = ru ? ll_ros_open("librcl.so") : nullptr;
  void *rr = rl ? ll_ros_open("librosidl_runtime_c.so") : nullptr;
  if (!ru || !rl || !rr) return false;
  struct { void *lib; const char *name; void **slot; } syms[] = {
#define S(lib, name, field) { lib, name, (void **) &R.field }
    S(ru, "rcutils_get_default_allocator", get_default_allocator), S(ru, "rcutils_error_is_set", error_is_set),
    S(ru, "rcutils_get_error_string", get_error_string), S(ru, "rcutils_reset_error", reset_error),
    S(ru, "rcutils_system_time_now", system_time_now), S(ru, "rcutils_string_array_fini", string_array_fini),
    S(rl, "rcl_init_options_init", init_options_init), S(rl, "rcl_init_options_set_domain_id", init_options_set_domain_id),
    S(rl, "rcl_init_options_fini", init_options_fini), S(rl, "rcl_init", init), S(rl, "rcl_shutdown", shutdown),
    S(rl, "rcl_context_fini", context_fini),
    S(rl, "rcl_node_get_default_options", node_get_default_options), S(rl, "rcl_node_init", node_init), S(rl, "rcl_node_fini", node_fini),
    S(rl, "rcl_publisher_get_default_options", publisher_get_default_options), S(rl, "rcl_publisher_init", publisher_init),
    S(rl, "rcl_publisher_fini", publisher_fini), S(rl, "rcl_publish", publish),
    S(rl, "rcl_publisher_get_subscription_count", publisher_get_subscription_count),
    S(rl, "rcl_subscription_get_default_options", subscription_get_default_options), S(rl, "rcl_subscription_init", subscription_init),
    S(rl, "rcl_subscription_fini", subscription_fini), S(rl, "rcl_take", take),
    S(rl, "rcl_subscription_get_publisher_count", subscription_get_publisher_count),
    S(rl, "rcl_service_get_default_options", service_get_default_options), S(rl, "rcl_service_init", service_init),
    S(rl, "rcl_service_fini", service_fini), S(rl, "rcl_take_request", take_request), S(rl, "rcl_send_response", send_response),
    S(rl, "rcl_client_get_default_options", client_get_default_options), S(rl, "rcl_client_init", client_init),
    S(rl, "rcl_client_fini", client_fini), S(rl, "rcl_send_request", send_request), S(rl, "rcl_take_response", take_response),
    S(rl, "rcl_service_server_is_available", service_server_is_available),
    S(rl, "rcl_wait_set_init", wait_set_init), S(rl, "rcl_wait_set_fini", wait_set_fini), S(rl, "rcl_wait_set_clear", wait_set_clear),
    S(rl, "rcl_wait_set_resize", wait_set_resize), S(rl, "rcl_wait_set_add_subscription", wait_set_add_subscription),
    S(rl, "rcl_wait_set_add_client", wait_set_add_client), S(rl, "rcl_wait_set_add_service", wait_set_add_service),
    S(rl, "rcl_wait_set_add_event", wait_set_add_event), S(rl, "rcl_wait", wait),
    S(rl, "rcl_subscription_event_init", subscription_event_init), S(rl, "rcl_publisher_event_init", publisher_event_init),
    S(rl, "rcl_take_event", take_event), S(rl, "rcl_event_fini", event_fini),
    S(rl, "rcl_get_topic_names_and_types", get_topic_names_and_types),
    S(rl, "rcl_get_service_names_and_types", get_service_names_and_types),
    S(rl, "rcl_names_and_types_fini", names_and_types_fini), S(rl, "rcl_get_node_names", get_node_names),
    S(rr, "rosidl_runtime_c__String__assign", string_assign),
#undef S
  };
  for (auto &s : syms) {
    *s.slot = dlsym(s.lib, s.name);
    if (!*s.slot) { ll_ros_why = std::string("ROS 2 library has no ") + s.name; return false; }
  }
  ll_ros_ok = true;
  return true;
}

// =============================================================================================
// Reading ROS structs through the measured offsets
// =============================================================================================
template <typename T> static inline T   ll_at(const void *base, long long off) { T v; memcpy(&v, (const char *) base + off, sizeof v); return v; }
template <typename T> static inline void ll_put(void *base, long long off, T v) { memcpy((char *) base + off, &v, sizeof v); }

//! The introspection description of one message type (a rosidl MessageMembers).
struct LLRosMM {
  const void *p;
  const char *ns()   const { return ll_at<const char *>(p, L.mm_ns); }
  const char *name() const { return ll_at<const char *>(p, L.mm_name); }
  uint32_t    count() const { return ll_at<uint32_t>(p, L.mm_count); }
  size_t      size() const { return ll_at<size_t>(p, L.mm_size); }
  const void *member(uint32_t i) const { return (const char *) ll_at<const void *>(p, L.mm_members) + (size_t) i * (size_t) L.mb_sz; }
  void init(void *m) const { ll_at<void (*)(void *, int)>(p, L.mm_init)(m, (int) L.init_all); }
  void fini(void *m) const { ll_at<void (*)(void *)>(p, L.mm_fini)(m); }
};
//! One member of a message (a rosidl MessageMember).
struct LLRosMB {
  const void *p;
  const char *name() const     { return ll_at<const char *>(p, L.mb_name); }
  long long   type() const     { return (long long) ll_at<uint8_t>(p, L.mb_type); }
  size_t      strbound() const { return ll_at<size_t>(p, L.mb_strbound); }
  LLRosMM     sub() const      { const void *ts = ll_at<const void *>(p, L.mb_members); return LLRosMM{ ll_at<const void *>(ts, L.ts_data) }; }
  bool        is_array() const { return ll_at<bool>(p, L.mb_is_array); }
  size_t      array_size() const { return ll_at<size_t>(p, L.mb_array_size); }
  bool        is_bounded() const { return ll_at<bool>(p, L.mb_is_bound); }
  uint32_t    offset() const   { return ll_at<uint32_t>(p, L.mb_offset); }
  bool        is_fixed() const { return is_array() && !is_bounded() && array_size() > 0; }
  size_t      n(const void *f) const { return ll_at<size_t (*)(const void *)>(p, L.mb_size_fn)(f); }
  const void *cget(const void *f, size_t i) const { return ll_at<const void *(*)(const void *, size_t)>(p, L.mb_get_const_fn)(f, i); }
  void       *get(void *f, size_t i) const { return ll_at<void *(*)(void *, size_t)>(p, L.mb_get_fn)(f, i); }
  bool        resize(void *f, size_t k) const { auto fn = ll_at<bool (*)(void *, size_t)>(p, L.mb_resize_fn); return fn && fn(f, k); }
};

// =============================================================================================
// Types, found by name
// =============================================================================================
struct LLRosType {
  std::string name;                  //!< as given: pkg/msg/Type or pkg/srv/Type
  bool srv = false;
  const void *ts = nullptr;          //!< rosidl_message_type_support_t* or rosidl_service_type_support_t*
  LLRosMM mm{nullptr}, req{nullptr}, resp{nullptr};
};
static std::unordered_map<std::string, LLRosType *> ll_ros_types;    //!< never unloaded: callers hold their function pointers

static std::string ll_ros_errstr()
{
  std::string s;
  if (R.error_is_set && R.error_is_set()) { s = R.get_error_string().str; R.reset_error(); }
  return s;
}

static void ll_ros_need(Lamb &lamb, const char *me)
{
  if (!ll_ros_load()) throw lamb.mk_syserror("%s: %s", me, ll_ros_why.c_str());
}

static void ll_ros_check(Lamb &lamb, LLRet r, const char *me, const char *what)
{
  if (r == (LLRet) L.ret_ok) return;
  std::string e = ll_ros_errstr();
  throw lamb.mk_syserror("%s: %s failed (%s): %s", me, what, ascii.dec((LL_int32) r), e.c_str());
}

static LLRosType *ll_ros_type(Lamb &lamb, const std::string &full, bool want_srv, const char *me)
{
  auto it = ll_ros_types.find(full);
  if (it != ll_ros_types.end()) {
    if (it->second->srv != want_srv) throw lamb.mk_syserror("%s: %s is a %s type", me, full.c_str(), it->second->srv ? "service" : "message");
    return it->second;
  }
  size_t a = full.find('/'), b = a == std::string::npos ? a : full.find('/', a + 1);
  if (a == std::string::npos || b == std::string::npos || full.find('/', b + 1) != std::string::npos)
    throw lamb.mk_syserror("%s: '%s' is not pkg/msg/Type or pkg/srv/Type", me, full.c_str());
  std::string pkg = full.substr(0, a), kind = full.substr(a + 1, b - a - 1), name = full.substr(b + 1);
  if (kind != "msg" && kind != "srv") throw lamb.mk_syserror("%s: '%s' is not pkg/msg/Type or pkg/srv/Type", me, full.c_str());
  bool srv = kind == "srv";
  if (srv != want_srv) throw lamb.mk_syserror("%s: %s is a %s type", me, full.c_str(), srv ? "service" : "message");
  const char *what = srv ? "service" : "message";
  const void *handle[2] = { nullptr, nullptr };
  const char *tsk[2] = { "rosidl_typesupport_c", "rosidl_typesupport_introspection_c" };
  for (int i = 0; i < 2; i++) {
    std::string lib = "lib" + pkg + "__" + tsk[i] + ".so";
    std::string sym = std::string(tsk[i]) + "__get_" + what + "_type_support_handle__" + pkg + "__" + kind + "__" + name;
    void *h = dlopen(lib.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!h) throw lamb.mk_syserror("%s: type %s: cannot open %s (is the package installed?)", me, full.c_str(), lib.c_str());
    void *f = dlsym(h, sym.c_str());
    if (!f) throw lamb.mk_syserror("%s: type %s: %s has no %s", me, full.c_str(), lib.c_str(), sym.c_str());
    handle[i] = ((const void *(*)()) f)();
  }
  LLRosType *t = new LLRosType;
  t->name = full;  t->srv = srv;  t->ts = handle[0];
  const void *intro = ll_at<const void *>(handle[1], L.ts_data);
  if (srv) { t->req = LLRosMM{ ll_at<const void *>(intro, L.sm_request) }; t->resp = LLRosMM{ ll_at<const void *>(intro, L.sm_response) }; }
  else t->mm = LLRosMM{ intro };
  ll_ros_types[full] = t;
  return t;
}

//! A message buffer of one type: allocated, initialised to the type's defaults, finished on exit.
struct LLRosMsg {
  LLRosMM mm; void *p;
  explicit LLRosMsg(LLRosMM m) : mm(m), p(calloc(1, m.size())) { if (!p) throw std::bad_alloc(); mm.init(p); }
  ~LLRosMsg() { mm.fini(p); free(p); }
  LLRosMsg(const LLRosMsg &) = delete;
  LLRosMsg &operator=(const LLRosMsg &) = delete;
};

// =============================================================================================
// ROS -> Scheme.  Every value is freshly allocated; each builder roots its accumulator per step.
// =============================================================================================
static Sexpr_t ll_ros_msg_to_scm(Lamb &lamb, LLRosMM mm, const void *msg, Sexpr_t env_exec, const char *me);

static Sexpr_t ll_ros_scalar_to_scm(Lamb &lamb, long long t, const void *v, Sexpr_t env_exec, const char *me)
{
  if (t == L.t_float)   return lamb.mk_float32(*(const float *) v, env_exec);
  if (t == L.t_double)  return lamb.mk_float64(*(const double *) v, env_exec);
  if (t == L.t_boolean) return *(const bool *) v ? HASHT : HASHF;
  if (t == L.t_uint8 || t == L.t_octet || t == L.t_char) return lamb.mk_integer((LL_int64) *(const uint8_t *) v, env_exec);
  if (t == L.t_int8)    return lamb.mk_integer((LL_int64) *(const int8_t *) v, env_exec);
  if (t == L.t_uint16)  return lamb.mk_integer((LL_int64) *(const uint16_t *) v, env_exec);
  if (t == L.t_int16)   return lamb.mk_integer((LL_int64) *(const int16_t *) v, env_exec);
  if (t == L.t_uint32)  return lamb.mk_integer((LL_int64) *(const uint32_t *) v, env_exec);
  if (t == L.t_int32)   return lamb.mk_integer((LL_int64) *(const int32_t *) v, env_exec);
  if (t == L.t_int64)   return lamb.mk_integer((LL_int64) *(const int64_t *) v, env_exec);
  if (t == L.t_uint64) {
    uint64_t u = *(const uint64_t *) v;
    if (u > (uint64_t) INT64_MAX) throw lamb.mk_syserror("%s: a uint64 field holds %s, above the int64 range this binding reads", me, ascii.dec((LL_int64) (u >> 1)));
    return lamb.mk_integer((LL_int64) u, env_exec);
  }
  if (t == L.t_string) {
    const char *s = ll_at<const char *>(v, L.str_data);
    size_t n = ll_at<size_t>(v, L.str_size);
    return lamb.mk_string((LL_int32) n, s ? s : "", env_exec);
  }
  throw lamb.mk_syserror("%s: ROS field type %s (wide string, wide char or long double) is not supported", me, ascii.dec((LL_int32) t));
}

//! A typed array of `n` elements of Cell type `tag`, filled by `fill(dst)`.
template <typename F>
static Sexpr_t ll_ros_new_array(Lamb &lamb, LL_int32 tag, size_t n, Sexpr_t env_exec, F fill)
{
  LL_int32 dims[1] = { (LL_int32) n };
  Sexpr_t a = lamb.mk_array(tag, dims, 1, env_exec);
  LL_int32 len; ByteVec_t data;
  lamb.cdr(a)->any_bvec_get_info(len, data);
  if (n) fill((void *) data);
  return a;
}

static Sexpr_t ll_ros_array_to_scm(Lamb &lamb, LLRosMB mb, const void *f, Sexpr_t env_exec, const char *me)
{
  long long t = mb.type();
  size_t n = mb.n(f);
  const void *d0 = n ? mb.cget(f, 0) : nullptr;     //!< elements of a primitive array are contiguous
  if (t == L.t_uint8 || t == L.t_octet || t == L.t_char) return lamb.mk_bytevector((LL_int32) n, (Bytest_t) d0, env_exec);
  if (t == L.t_float)  return ll_ros_new_array(lamb, Cell::T_FLOAT32, n, env_exec, [&](void *d) { memcpy(d, d0, n * 4); });
  if (t == L.t_double) return ll_ros_new_array(lamb, Cell::T_FLOAT64, n, env_exec, [&](void *d) { memcpy(d, d0, n * 8); });
  if (t == L.t_int32)  return ll_ros_new_array(lamb, Cell::T_INT32, n, env_exec, [&](void *d) { memcpy(d, d0, n * 4); });
  if (t == L.t_int64)  return ll_ros_new_array(lamb, Cell::T_INT64, n, env_exec, [&](void *d) { memcpy(d, d0, n * 8); });
  if (t == L.t_int8)   return ll_ros_new_array(lamb, Cell::T_INT32, n, env_exec, [&](void *d) { for (size_t i = 0; i < n; i++) ((int32_t *) d)[i] = ((const int8_t *) d0)[i]; });
  if (t == L.t_int16)  return ll_ros_new_array(lamb, Cell::T_INT32, n, env_exec, [&](void *d) { for (size_t i = 0; i < n; i++) ((int32_t *) d)[i] = ((const int16_t *) d0)[i]; });
  if (t == L.t_uint16) return ll_ros_new_array(lamb, Cell::T_INT32, n, env_exec, [&](void *d) { for (size_t i = 0; i < n; i++) ((int32_t *) d)[i] = ((const uint16_t *) d0)[i]; });
  if (t == L.t_uint32) return ll_ros_new_array(lamb, Cell::T_INT64, n, env_exec, [&](void *d) { for (size_t i = 0; i < n; i++) ((int64_t *) d)[i] = ((const uint32_t *) d0)[i]; });
  //! booleans, uint64, strings and messages: a Scheme vector, element by element
  Sexpr_t vec = lamb.mk_vector((LL_int32) n, NIL, env_exec);
  mop3_gc_frame({ rootstack.push(vec);
    for (size_t i = 0; i < n; i++) {
      Sexpr_t e;
      if (t == L.t_message) e = ll_ros_msg_to_scm(lamb, mb.sub(), mb.cget(f, i), env_exec, me);
      else                  e = ll_ros_scalar_to_scm(lamb, t, mb.cget(f, i), env_exec, me);
      lamb.vector_set_bang(vec, (LL_int32) i, e);
    }
  });
  return vec;
}

static Sexpr_t ll_ros_msg_to_scm(Lamb &lamb, LLRosMM mm, const void *msg, Sexpr_t env_exec, const char *me)
{
  Sexpr_t acc = NIL;
  for (uint32_t k = mm.count(); k-- > 0; ) {          //!< last field first, so the list comes out in order
    LLRosMB mb{ mm.member(k) };
    const void *f = (const char *) msg + mb.offset();
    mop3_gc_frame({ rootstack.push(acc);
      Sexpr_t v;
      if (mb.is_array())                 v = ll_ros_array_to_scm(lamb, mb, f, env_exec, me);
      else if (mb.type() == L.t_message) v = ll_ros_msg_to_scm(lamb, mb.sub(), f, env_exec, me);
      else                               v = ll_ros_scalar_to_scm(lamb, mb.type(), f, env_exec, me);
      rootstack.push(v);
      Sexpr_t key = lamb.mk_symbol(mb.name(), env_exec);
      acc = lamb.cons(lamb.cons(key, v, env_exec), acc, env_exec);
    });
  }
  return acc;
}

// =============================================================================================
// Scheme -> ROS.  Reads only; a wrong field, type, length or range RAISES -- nothing is dropped,
// wrapped or converted silently.
// =============================================================================================
static void ll_ros_scm_to_msg(Lamb &lamb, LLRosMM mm, void *msg, Sexpr_t alist, const char *me);

static const char *ll_ros_tname(long long t)
{
  if (t == L.t_float) return "float32";   if (t == L.t_double) return "float64"; if (t == L.t_boolean) return "bool";
  if (t == L.t_uint8) return "uint8";     if (t == L.t_octet) return "byte";     if (t == L.t_char) return "char";
  if (t == L.t_int8) return "int8";       if (t == L.t_uint16) return "uint16";  if (t == L.t_int16) return "int16";
  if (t == L.t_uint32) return "uint32";   if (t == L.t_int32) return "int32";    if (t == L.t_uint64) return "uint64";
  if (t == L.t_int64) return "int64";     if (t == L.t_string) return "string";  if (t == L.t_message) return "message";
  return "unsupported";
}

static void ll_ros_int_range(long long t, long long &lo, long long &hi)
{
  lo = 0; hi = 0;
  if (t == L.t_uint8 || t == L.t_octet || t == L.t_char) { lo = 0; hi = 255; }
  else if (t == L.t_int8)   { lo = -128; hi = 127; }
  else if (t == L.t_uint16) { lo = 0; hi = 65535; }
  else if (t == L.t_int16)  { lo = -32768; hi = 32767; }
  else if (t == L.t_uint32) { lo = 0; hi = 4294967295LL; }
  else if (t == L.t_int32)  { lo = INT32_MIN; hi = INT32_MAX; }
  else if (t == L.t_uint64) { lo = 0; hi = INT64_MAX; }
  else if (t == L.t_int64)  { lo = INT64_MIN; hi = INT64_MAX; }
}

static bool ll_ros_is_int_type(long long t)
{
  return t == L.t_uint8 || t == L.t_octet || t == L.t_char || t == L.t_int8 || t == L.t_uint16 || t == L.t_int16
      || t == L.t_uint32 || t == L.t_int32 || t == L.t_uint64 || t == L.t_int64;
}

//! Store one scalar.  `what` names the field for the error.
static void ll_ros_put_scalar(Lamb &lamb, long long t, void *dst, Sexpr_t v, const char *me, const char *what)
{
  if (t == L.t_boolean) {
    if (v != HASHT && v != HASHF) throw lamb.mk_syserror("%s: %s is a bool: give #t or #f", me, what);
    *(bool *) dst = (v == HASHT);
  }
  else if (t == L.t_float || t == L.t_double) {
    if (!v->is_any_int() && !v->is_any_real()) throw lamb.mk_syserror("%s: %s is a %s: give a number", me, what, ll_ros_tname(t));
    double x = v->coerce_float64();
    if (t == L.t_float) *(float *) dst = (float) x; else *(double *) dst = x;
  }
  else if (ll_ros_is_int_type(t)) {
    if (!v->is_any_int() || v->type() == Cell::T_BIGNUM) throw lamb.mk_syserror("%s: %s is a %s: give an exact integer in its range", me, what, ll_ros_tname(t));
    long long x = (long long) v->coerce_int64(), lo, hi;
    ll_ros_int_range(t, lo, hi);
    if (x < lo || x > hi) throw lamb.mk_syserror("%s: %s is a %s: %s is out of range", me, what, ll_ros_tname(t), ascii.dec((LL_int64) x));
    if (t == L.t_uint8 || t == L.t_octet || t == L.t_char) *(uint8_t *) dst = (uint8_t) x;
    else if (t == L.t_int8)   *(int8_t *) dst = (int8_t) x;
    else if (t == L.t_uint16) *(uint16_t *) dst = (uint16_t) x;
    else if (t == L.t_int16)  *(int16_t *) dst = (int16_t) x;
    else if (t == L.t_uint32) *(uint32_t *) dst = (uint32_t) x;
    else if (t == L.t_int32)  *(int32_t *) dst = (int32_t) x;
    else if (t == L.t_uint64) *(uint64_t *) dst = (uint64_t) x;
    else                      *(int64_t *) dst = (int64_t) x;
  }
  else if (t == L.t_string) {
    if (!v->is_any_str_atom()) throw lamb.mk_syserror("%s: %s is a string", me, what);
    LL_int32 n; CharVec_t c;
    v->any_str_get_info(n, c);
    std::string s(c, (size_t) n);
    if (!R.string_assign(dst, s.c_str())) throw lamb.mk_syserror("%s: %s: string assignment failed", me, what);
  }
  else throw lamb.mk_syserror("%s: %s has a ROS type this binding does not write (%s)", me, what, ll_ros_tname(t));
}

//! A Scheme list or vector as a C++ vector of its elements (list cells are read, not copied).
static bool ll_ros_elements(Lamb &lamb, Sexpr_t v, std::vector<Sexpr_t> &out)
{
  if (v->is_any_svec_atom()) {
    LL_int32 n; Sexpr_t *e;
    v->any_svec_get_info(n, e);
    out.assign(e, e + n);
    return true;
  }
  if (v == NIL || v->is_pair()) {
    for (Sexpr_t p = v; p != NIL; p = lamb.cdr(p)) { if (!p->is_pair()) return false; out.push_back(lamb.car(p)); }
    return true;
  }
  return false;
}

//! A typed numeric array: its element tag, element count and data, or false.
static bool ll_ros_typed_array(Sexpr_t a, LL_int32 &tag, size_t &n, const void *&data)
{
  if (!a->is_pair()) return false;
  Sexpr_t shape = a->prechecked_anypair_get_car(), d = a->prechecked_anypair_get_cdr();
  if (!a->car_is_ptr() || !a->cdr_is_ptr() || !shape->is_any_bvec_atom() || !d->is_any_bvec_atom()) return false;
  tag = shape->bvec_elem_type();
  if (tag != Cell::T_INT32 && tag != Cell::T_INT64 && tag != Cell::T_FLOAT32 && tag != Cell::T_FLOAT64) return false;
  LL_int32 len; ByteVec_t p;
  d->any_bvec_get_info(len, p);
  n = (size_t) len / ((tag == Cell::T_INT32 || tag == Cell::T_FLOAT32) ? 4 : 8);
  data = p;
  return true;
}

static void ll_ros_put_array(Lamb &lamb, LLRosMB mb, void *f, Sexpr_t v, const char *me, const char *what)
{
  long long t = mb.type();
  size_t esz = 0;
  if (t == L.t_float || t == L.t_int32 || t == L.t_uint32) esz = 4;
  else if (t == L.t_double || t == L.t_int64 || t == L.t_uint64) esz = 8;
  else if (t == L.t_uint8 || t == L.t_octet || t == L.t_char || t == L.t_int8 || t == L.t_boolean) esz = 1;
  else if (t == L.t_uint16 || t == L.t_int16) esz = 2;

  //! the source, in one of three forms: a bytevector, a typed array, or a list/vector of values
  const void *raw = nullptr; size_t count = 0; LL_int32 tag = 0;
  std::vector<Sexpr_t> elems;
  bool is_bvec = v->is_any_bvec_atom(), is_tarr = !is_bvec && ll_ros_typed_array(v, tag, count, raw);
  if (is_bvec) {
    if (!(t == L.t_uint8 || t == L.t_octet || t == L.t_char)) throw lamb.mk_syserror("%s: %s is %s[]: a bytevector only fills uint8, byte or char arrays", me, what, ll_ros_tname(t));
    LL_int32 len; ByteVec_t p; v->any_bvec_get_info(len, p); raw = p; count = (size_t) len;
  }
  else if (is_tarr) {
    LL_int32 want = t == L.t_float ? Cell::T_FLOAT32 : t == L.t_double ? Cell::T_FLOAT64
                  : (t == L.t_int32 || t == L.t_int8 || t == L.t_int16 || t == L.t_uint16) ? Cell::T_INT32
                  : (t == L.t_int64 || t == L.t_uint32 || t == L.t_uint64) ? Cell::T_INT64 : -1;
    if (tag != want) throw lamb.mk_syserror("%s: %s is %s[]: this typed array has the wrong element type", me, what, ll_ros_tname(t));
  }
  else if (!ll_ros_elements(lamb, v, elems)) throw lamb.mk_syserror("%s: %s is an array: give a list, a vector%s", me, what,
                                                                     esz ? ", a typed array or a bytevector" : "");
  else count = elems.size();

  //! length: exact for a fixed array, within the bound for a bounded one
  AsciiConverter a1, a2;
  if (mb.is_fixed() && count != mb.array_size())
    throw lamb.mk_syserror("%s: %s holds exactly %s elements, given %s", me, what, a1.dec((LL_int64) mb.array_size()), a2.dec((LL_int64) count));
  if (mb.is_bounded() && count > mb.array_size())
    throw lamb.mk_syserror("%s: %s holds at most %s elements, given %s", me, what, a1.dec((LL_int64) mb.array_size()), a2.dec((LL_int64) count));
  if (!mb.is_fixed() && !mb.resize(f, count)) throw lamb.mk_syserror("%s: %s: could not size the array to %s", me, what, ascii.dec((LL_int64) count));
  if (count == 0) return;

  if (is_bvec || (is_tarr && ((t == L.t_float && tag == Cell::T_FLOAT32) || (t == L.t_double && tag == Cell::T_FLOAT64)
                              || (t == L.t_int32 && tag == Cell::T_INT32) || (t == L.t_int64 && tag == Cell::T_INT64)))) {
    memcpy(mb.get(f, 0), raw, count * esz);                         //!< same representation: one copy
    return;
  }
  if (is_tarr) {                                                     //!< a narrower ROS type: each element range-checked
    long long lo, hi; ll_ros_int_range(t, lo, hi);
    for (size_t i = 0; i < count; i++) {
      long long x = tag == Cell::T_INT32 ? (long long) ((const int32_t *) raw)[i] : (long long) ((const int64_t *) raw)[i];
      if (x < lo || x > hi) throw lamb.mk_syserror("%s: %s[%s] is a %s: %s is out of range", me, what, a1.dec((LL_int64) i), ll_ros_tname(t), a2.dec((LL_int64) x));
      void *d = mb.get(f, i);
      if (t == L.t_int8) *(int8_t *) d = (int8_t) x; else if (t == L.t_int16) *(int16_t *) d = (int16_t) x;
      else if (t == L.t_uint16) *(uint16_t *) d = (uint16_t) x; else if (t == L.t_uint32) *(uint32_t *) d = (uint32_t) x;
      else *(uint64_t *) d = (uint64_t) x;
    }
    return;
  }
  for (size_t i = 0; i < count; i++) {
    std::string w = std::string(what) + "[" + std::to_string(i) + "]";
    if (t == L.t_message) ll_ros_scm_to_msg(lamb, mb.sub(), mb.get(f, i), elems[i], me);
    else                  ll_ros_put_scalar(lamb, t, mb.get(f, i), elems[i], me, w.c_str());
  }
}

static void ll_ros_scm_to_msg(Lamb &lamb, LLRosMM mm, void *msg, Sexpr_t alist, const char *me)
{
  if (alist != NIL && !alist->is_pair()) throw lamb.mk_syserror("%s: a %s/%s message is given as an alist ((field . value) ...)", me, mm.ns(), mm.name());
  for (Sexpr_t p = alist; p != NIL; p = lamb.cdr(p)) {
    if (!p->is_pair()) throw lamb.mk_syserror("%s: a message alist must be a proper list", me);
    Sexpr_t entry = lamb.car(p);
    if (!entry->is_pair()) throw lamb.mk_syserror("%s: each message entry is (field . value)", me);
    Sexpr_t key = lamb.car(entry);
    if (!key->is_any_sym_atom()) throw lamb.mk_syserror("%s: a message field name is a symbol", me);
    const char *fname = key->any_sym_get_chars();
    LLRosMB mb{nullptr};
    for (uint32_t k = 0; k < mm.count() && !mb.p; k++) { LLRosMB c{ mm.member(k) }; if (strcmp(c.name(), fname) == 0) mb = c; }
    if (!mb.p) throw lamb.mk_syserror("%s: %s/%s has no field '%s'", me, mm.ns(), mm.name(), fname);
    void *f = (char *) msg + mb.offset();
    Sexpr_t v = lamb.cdr(entry);
    if (mb.is_array())                 ll_ros_put_array(lamb, mb, f, v, me, fname);
    else if (mb.type() == L.t_message) ll_ros_scm_to_msg(lamb, mb.sub(), f, v, me);
    else {
      if (mb.type() == L.t_string && mb.strbound() && v->is_any_str_atom() && (size_t) v->any_str_get_length() > mb.strbound())
        throw lamb.mk_syserror("%s: %s is a string of at most %s bytes", me, fname, ascii.dec((LL_int64) mb.strbound()));
      ll_ros_put_scalar(lamb, mb.type(), f, v, me, fname);
    }
  }
}

// =============================================================================================
// Objects.  A Scheme cell owns each; its destructor runs in the sweep, so it only queues the
// object, and ll_ros_drain() finishes it outside the collector.  A child keeps its node's memory
// alive (refs), so a node is finished only after every child -- whatever order they die in.
// =============================================================================================
enum { LL_ROS_NODE = 1, LL_ROS_PUB, LL_ROS_SUB, LL_ROS_CLIENT, LL_ROS_SERVICE };

struct LLRosObj {
  int kind = 0;
  LL_int32 id = 0;
  bool live = false;            //!< the rcl entity exists (not yet finished)
  bool cell_dead = false;       //!< the owning Scheme cell has been collected
  LLRosObj *node = nullptr;     //!< the parent node (children only)
  LLRosType *type = nullptr;
  void *h = nullptr;            //!< the rcl handle
  void *ev = nullptr;           //!< the QoS-incompatibility event, when the middleware offers one
  LLRosObj *reap_next = nullptr;
  // node only
  void *ctx = nullptr, *opts = nullptr, *ws = nullptr;
  bool ws_init = false;
  size_t ws_n[4] = {0, 0, 0, 0};
  int refs = 0;                 //!< child structs not yet freed
  std::vector<LLRosObj *> kids; //!< live children
};

static LL_int32 ll_ros_next_id = 1;
static LLRosObj *ll_ros_reap = nullptr;
static std::vector<LLRosObj *> ll_ros_nodes;           //!< live nodes, for the exit hook
static long long ll_ros_stat_created = 0, ll_ros_stat_finished = 0, ll_ros_stat_freed = 0, ll_ros_stat_order = 0;

static void ll_ros_destroyer(void *p)                  //!< GC destructor: runs in the sweep; queue only
{
  LLRosObj *o = (LLRosObj *) p;
  o->reap_next = ll_ros_reap;
  ll_ros_reap = o;
}

static void ll_ros_finish(LLRosObj *o);

static void ll_ros_finish_child(LLRosObj *o)
{
  if (!o->live) return;
  LLRosObj *n = o->node;
  if (!n->live) ll_ros_stat_order++;                   //!< must stay 0: a node finished before its child
  if (o->ev) { R.event_fini(o->ev); free(o->ev); o->ev = nullptr; }
  if (o->kind == LL_ROS_PUB)          R.publisher_fini(o->h, n->h);
  else if (o->kind == LL_ROS_SUB)     R.subscription_fini(o->h, n->h);
  else if (o->kind == LL_ROS_CLIENT)  R.client_fini(o->h, n->h);
  else if (o->kind == LL_ROS_SERVICE) R.service_fini(o->h, n->h);
  ll_ros_errstr();
  o->live = false;
  ll_ros_stat_finished++;
  for (auto it = n->kids.begin(); it != n->kids.end(); ++it) if (*it == o) { n->kids.erase(it); break; }
}

//! Finish a node's rcl state: its live children first, then the wait set, the node and the context.
static void ll_ros_finish(LLRosObj *o)
{
  if (o->kind != LL_ROS_NODE) { ll_ros_finish_child(o); return; }
  if (!o->live) return;
  while (!o->kids.empty()) ll_ros_finish_child(o->kids.back());
  if (o->ws_init) { R.wait_set_fini(o->ws); o->ws_init = false; }
  R.node_fini(o->h);
  R.shutdown(o->ctx);
  R.context_fini(o->ctx);
  R.init_options_fini(o->opts);
  ll_ros_errstr();
  o->live = false;
  ll_ros_stat_finished++;
  for (auto it = ll_ros_nodes.begin(); it != ll_ros_nodes.end(); ++it) if (*it == o) { ll_ros_nodes.erase(it); break; }
}

static void ll_ros_free(LLRosObj *o)
{
  free(o->h); free(o->ctx); free(o->opts); free(o->ws);
  delete o;
  ll_ros_stat_freed++;
}

//! A node's memory goes when its cell is dead and no child struct still points at it.
static void ll_ros_release_node_if_unused(LLRosObj *n)
{
  if (n->cell_dead && n->refs == 0) { ll_ros_finish(n); ll_ros_free(n); }
}

static long ll_ros_drain()
{
  long count = 0;
  while (ll_ros_reap) {
    LLRosObj *o = ll_ros_reap;
    ll_ros_reap = o->reap_next;
    o->cell_dead = true;
    count++;
    if (o->kind == LL_ROS_NODE) { ll_ros_release_node_if_unused(o); continue; }
    ll_ros_finish(o);
    LLRosObj *n = o->node;
    ll_ros_free(o);
    n->refs--;
    ll_ros_release_node_if_unused(n);
  }
  return count;
}

static void ll_ros_atexit()
{
  while (!ll_ros_nodes.empty()) ll_ros_finish(ll_ros_nodes.back());
}

static Sexpr_t ll_ros_wrap(Lamb &lamb, LLRosObj *o, Sexpr_t env_exec)
{
  ll_ros_stat_created++;
  CPPDeleterPtr del = &ll_ros_destroyer;
  return lamb.tcons(Cell::T_CPP_HEAP, (Word_t) del, (Word_t) o, env_exec);
}

static LLRosObj *ll_ros_obj(Lamb &lamb, Sexpr_t cell, int kind, const char *me)
{
  if (cell->type() != Cell::T_CPP_HEAP || cell->prechecked_cppobj_get_deleter() != &ll_ros_destroyer)
    throw lamb.mk_syserror("%s: not a ROS object", me);
  LLRosObj *o = (LLRosObj *) cell->prechecked_cppobj_get_ptr();
  if (kind && o->kind != kind) throw lamb.mk_syserror("%s: wrong kind of ROS object", me);
  if (!o->live) throw lamb.mk_syserror("%s: this ROS object has been destroyed", me);
  if (o->node && !o->node->live) throw lamb.mk_syserror("%s: this ROS object's node has been destroyed", me);
  return o;
}

static void *ll_ros_zalloc(long long n) { void *p = calloc(1, (size_t) n); if (!p) throw std::bad_alloc(); return p; }

static std::string ll_ros_str(Lamb &lamb, Sexpr_t s, const char *me, const char *what)
{
  if (!s->is_any_str_atom()) throw lamb.mk_syserror("%s: %s must be a string", me, what);
  LL_int32 n; CharVec_t c; s->any_str_get_info(n, c);
  return std::string(c, (size_t) n);
}

//! QoS from an alist: (reliability . reliable|best-effort) (durability . volatile|transient-local)
//! (history . keep-last|keep-all) (depth . n) (deadline-ms . n) (lifespan-ms . n).  Unknown keys raise.
static void ll_ros_apply_qos(Lamb &lamb, void *q, Sexpr_t alist, const char *me)
{
  for (Sexpr_t p = alist; p != NIL; p = lamb.cdr(p)) {
    Sexpr_t e = lamb.car(p);
    if (!e->is_pair() || !lamb.car(e)->is_any_sym_atom()) throw lamb.mk_syserror("%s: QoS is an alist ((key . value) ...)", me);
    std::string k = lamb.car(e)->any_sym_get_chars();
    Sexpr_t v = lamb.cdr(e);
    std::string s = v->is_any_sym_atom() ? v->any_sym_get_chars() : "";
    if (k == "reliability") {
      if (s == "reliable") ll_put<int>(q, L.q_reliability, (int) L.rel_reliable);
      else if (s == "best-effort") ll_put<int>(q, L.q_reliability, (int) L.rel_best_effort);
      else throw lamb.mk_syserror("%s: reliability is reliable or best-effort", me);
    }
    else if (k == "durability") {
      if (s == "volatile") ll_put<int>(q, L.q_durability, (int) L.dur_volatile);
      else if (s == "transient-local") ll_put<int>(q, L.q_durability, (int) L.dur_transient_local);
      else throw lamb.mk_syserror("%s: durability is volatile or transient-local", me);
    }
    else if (k == "history") {
      if (s == "keep-last") ll_put<int>(q, L.q_history, (int) L.hist_keep_last);
      else if (s == "keep-all") ll_put<int>(q, L.q_history, (int) L.hist_keep_all);
      else throw lamb.mk_syserror("%s: history is keep-last or keep-all", me);
    }
    else if (k == "depth") {
      if (!v->is_any_int() || v->coerce_int64() < 1) throw lamb.mk_syserror("%s: depth is a positive integer", me);
      ll_put<size_t>(q, L.q_depth, (size_t) v->coerce_int64());
    }
    else if (k == "deadline-ms" || k == "lifespan-ms") {
      if (!v->is_any_int() || v->coerce_int64() < 0) throw lamb.mk_syserror("%s: %s is a non-negative integer", me, k.c_str());
      long long ms = v->coerce_int64(), off = k == "deadline-ms" ? L.q_deadline : L.q_lifespan;
      ll_put<uint64_t>(q, off + L.time_sec, (uint64_t) (ms / 1000));
      ll_put<uint64_t>(q, off + L.time_nsec, (uint64_t) ((ms % 1000) * 1000000));
    }
    else throw lamb.mk_syserror("%s: unknown QoS key '%s'", me, k.c_str());
  }
}

// =============================================================================================
// Primitives
// =============================================================================================

//! (%ros-available?) -> #t when the sourced ROS 2 installation could be opened.  Never raises.
Sexpr_t mop3_ros_available(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  (void) lamb; (void) sexpr; (void) env_exec;
  return ll_ros_load() ? HASHT : HASHF;
}

//! (%ros-status) -> (distro reason) : the distro name and, when unavailable, why.
Sexpr_t mop3_ros_status(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("%ros-status");
  (void) sexpr;
  ll_try {
    ll_ros_load();
    Sexpr_t res = NIL;
    mop3_gc_frame({
      Sexpr_t why = lamb.mk_string((LL_int32) ll_ros_why.size(), ll_ros_why.c_str(), env_exec);
      rootstack.push(why);
      Sexpr_t d = lamb.mk_string((LL_int32) ll_ros_distro.size(), ll_ros_distro.c_str(), env_exec);
      rootstack.push(d);
      res = lamb.cons(d, lamb.cons(why, NIL, env_exec), env_exec);
    });
    return res;
  }
  ll_catch();
}

//! (%ros-node name namespace domain-or-#f) -> node
Sexpr_t mop3_ros_node(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-node");
  ll_try {
    ll_ros_need(lamb, me);
    ll_ros_drain();
    std::string name = ll_ros_str(lamb, lamb.car(sexpr), me, "the node name");
    std::string ns = ll_ros_str(lamb, lamb.cadr(sexpr), me, "the namespace");
    Sexpr_t dom = lamb.caddr(sexpr);
    LLRosObj *o = new LLRosObj;
    o->kind = LL_ROS_NODE;
    o->opts = ll_ros_zalloc(L.init_opts_sz);
    o->ctx = ll_ros_zalloc(L.context_sz);
    o->h = ll_ros_zalloc(L.node_sz);
    o->ws = ll_ros_zalloc(L.ws_sz);
    try {
      ll_ros_check(lamb, R.init_options_init(o->opts, R.get_default_allocator()), me, "rcl_init_options_init");
      if (dom != HASHF) {
        if (!dom->is_any_int() || dom->coerce_int64() < 0 || dom->coerce_int64() > 232) throw lamb.mk_syserror("%s: the domain id is 0..232", me);
        ll_ros_check(lamb, R.init_options_set_domain_id(o->opts, (size_t) dom->coerce_int64()), me, "rcl_init_options_set_domain_id");
      }
      ll_ros_check(lamb, R.init(0, nullptr, o->opts, o->ctx), me, "rcl_init");
      LLRosBig nopts = R.node_get_default_options();
      LLRet r = R.node_init(o->h, name.c_str(), ns.c_str(), o->ctx, &nopts);
      if (r != (LLRet) L.ret_ok) { R.shutdown(o->ctx); R.context_fini(o->ctx); ll_ros_check(lamb, r, me, "rcl_node_init"); }
    }
    catch (...) { R.init_options_fini(o->opts); ll_ros_errstr(); ll_ros_free(o); ll_ros_stat_freed--; throw; }
    o->live = true;
    o->id = ll_ros_next_id++;
    ll_ros_nodes.push_back(o);
    static bool hooked = false;
    if (!hooked) { atexit(ll_ros_atexit); hooked = true; }
    return ll_ros_wrap(lamb, o, env_exec);
  }
  ll_catch();
}

//! Create a child entity.  kind: PUB/SUB/CLIENT/SERVICE.  (%ros-<kind> node name type qos)
static Sexpr_t ll_ros_child(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec, int kind, const char *me)
{
  ll_ros_need(lamb, me);
  ll_ros_drain();
  LLRosObj *n = ll_ros_obj(lamb, lamb.car(sexpr), LL_ROS_NODE, me);
  std::string name = ll_ros_str(lamb, lamb.cadr(sexpr), me, "the topic or service name");
  std::string tname = ll_ros_str(lamb, lamb.caddr(sexpr), me, "the type");
  Sexpr_t qos = lamb.car(lamb.cdddr(sexpr));
  bool srv = kind == LL_ROS_CLIENT || kind == LL_ROS_SERVICE;
  LLRosType *t = ll_ros_type(lamb, tname, srv, me);
  LLRosObj *o = new LLRosObj;
  o->kind = kind; o->node = n; o->type = t;
  long long hsz = kind == LL_ROS_PUB ? L.pub_sz : kind == LL_ROS_SUB ? L.sub_sz : kind == LL_ROS_CLIENT ? L.cli_sz : L.srv_sz;
  o->h = ll_ros_zalloc(hsz);
  try {
    LLRosBig opts = kind == LL_ROS_PUB ? R.publisher_get_default_options() : kind == LL_ROS_SUB ? R.subscription_get_default_options()
                  : kind == LL_ROS_CLIENT ? R.client_get_default_options() : R.service_get_default_options();
    long long qoff = kind == LL_ROS_PUB ? L.pub_qos : kind == LL_ROS_SUB ? L.sub_qos : kind == LL_ROS_CLIENT ? L.cli_qos : L.srv_qos;
    ll_ros_apply_qos(lamb, opts.b + qoff, qos, me);
    LLRet r;
    if (kind == LL_ROS_PUB)         r = R.publisher_init(o->h, n->h, t->ts, name.c_str(), &opts);
    else if (kind == LL_ROS_SUB)    r = R.subscription_init(o->h, n->h, t->ts, name.c_str(), &opts);
    else if (kind == LL_ROS_CLIENT) r = R.client_init(o->h, n->h, t->ts, name.c_str(), &opts);
    else                            r = R.service_init(o->h, n->h, t->ts, name.c_str(), &opts);
    ll_ros_check(lamb, r, me, "creating the ROS entity");
  }
  catch (...) { free(o->h); delete o; throw; }
  o->live = true;
  o->id = ll_ros_next_id++;
  n->kids.push_back(o);
  n->refs++;
  if (kind == LL_ROS_PUB || kind == LL_ROS_SUB) {                    //!< QoS incompatibility, if the middleware reports it
    o->ev = ll_ros_zalloc(L.event_sz);
    LLRet r = kind == LL_ROS_SUB ? R.subscription_event_init(o->ev, o->h, (int) L.ev_sub_qos)
                                 : R.publisher_event_init(o->ev, o->h, (int) L.ev_pub_qos);
    if (r != (LLRet) L.ret_ok) { ll_ros_errstr(); free(o->ev); o->ev = nullptr; }
  }
  return ll_ros_wrap(lamb, o, env_exec);
}

Sexpr_t mop3_ros_publisher(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)    { ME("ros-publisher");    ll_try { return ll_ros_child(lamb, sexpr, env_exec, LL_ROS_PUB, me); } ll_catch(); }
Sexpr_t mop3_ros_subscription(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { ME("ros-subscribe");    ll_try { return ll_ros_child(lamb, sexpr, env_exec, LL_ROS_SUB, me); } ll_catch(); }
Sexpr_t mop3_ros_client(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)       { ME("ros-client");       ll_try { return ll_ros_child(lamb, sexpr, env_exec, LL_ROS_CLIENT, me); } ll_catch(); }
Sexpr_t mop3_ros_service(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)      { ME("ros-service");      ll_try { return ll_ros_child(lamb, sexpr, env_exec, LL_ROS_SERVICE, me); } ll_catch(); }

//! (%ros-id obj) -> the integer id that %ros-wait reports this object under.
Sexpr_t mop3_ros_id(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("%ros-id");
  ll_try {                                             //!< answers for a destroyed object too: cleanup needs it
    Sexpr_t c = lamb.car(sexpr);
    if (c->type() != Cell::T_CPP_HEAP || c->prechecked_cppobj_get_deleter() != &ll_ros_destroyer) throw lamb.mk_syserror("%s: not a ROS object", me);
    return lamb.mk_integer((LL_int64) ((LLRosObj *) c->prechecked_cppobj_get_ptr())->id, env_exec);
  }
  ll_catch();
}

//! (%ros-publish! pub alist)
Sexpr_t mop3_ros_publish(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-publish!");
  (void) env_exec;
  ll_try {
    LLRosObj *o = ll_ros_obj(lamb, lamb.car(sexpr), LL_ROS_PUB, me);
    LLRosMsg m(o->type->mm);
    ll_ros_scm_to_msg(lamb, m.mm, m.p, lamb.cadr(sexpr), me);
    ll_ros_check(lamb, R.publish(o->h, m.p, nullptr), me, "rcl_publish");
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%ros-send-request client alist) -> sequence number
Sexpr_t mop3_ros_send_request(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-call");
  ll_try {
    LLRosObj *o = ll_ros_obj(lamb, lamb.car(sexpr), LL_ROS_CLIENT, me);
    LLRosMsg m(o->type->req);
    ll_ros_scm_to_msg(lamb, m.mm, m.p, lamb.cadr(sexpr), me);
    long long seq = 0;
    ll_ros_check(lamb, R.send_request(o->h, m.p, &seq), me, "rcl_send_request");
    return lamb.mk_integer((LL_int64) seq, env_exec);
  }
  ll_catch();
}

//! (%ros-respond service header alist) : header is the bytevector %ros-wait gave with the request
Sexpr_t mop3_ros_respond(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-service");
  (void) env_exec;
  ll_try {
    LLRosObj *o = ll_ros_obj(lamb, lamb.car(sexpr), LL_ROS_SERVICE, me);
    Sexpr_t hdr = lamb.cadr(sexpr);
    LL_int32 hl; ByteVec_t hp;
    if (!hdr->is_any_bvec_atom()) throw lamb.mk_syserror("%s: bad request header", me);
    hdr->any_bvec_get_info(hl, hp);
    if (hl != (LL_int32) L.reqid_sz) throw lamb.mk_syserror("%s: bad request header", me);
    std::vector<unsigned char> id(hp, hp + hl);
    LLRosMsg m(o->type->resp);
    ll_ros_scm_to_msg(lamb, m.mm, m.p, lamb.caddr(sexpr), me);
    ll_ros_check(lamb, R.send_response(o->h, id.data(), m.p), me, "rcl_send_response");
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%ros-service-ready? client) -> #t when a server is available
Sexpr_t mop3_ros_service_ready(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-service-ready?");
  (void) env_exec;
  ll_try {
    LLRosObj *o = ll_ros_obj(lamb, lamb.car(sexpr), LL_ROS_CLIENT, me);
    bool a = false;
    ll_ros_check(lamb, R.service_server_is_available(o->node->h, o->h, &a), me, "rcl_service_server_is_available");
    return a ? HASHT : HASHF;
  }
  ll_catch();
}

//! (%ros-count obj) -> matched subscribers of a publisher, or matched publishers of a subscription
Sexpr_t mop3_ros_count(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-count");
  ll_try {
    LLRosObj *o = ll_ros_obj(lamb, lamb.car(sexpr), 0, me);
    size_t c = 0;
    if (o->kind == LL_ROS_PUB) ll_ros_check(lamb, R.publisher_get_subscription_count(o->h, &c), me, "rcl_publisher_get_subscription_count");
    else if (o->kind == LL_ROS_SUB) ll_ros_check(lamb, R.subscription_get_publisher_count(o->h, &c), me, "rcl_subscription_get_publisher_count");
    else throw lamb.mk_syserror("%s: needs a publisher or a subscription", me);
    return lamb.mk_integer((LL_int64) c, env_exec);
  }
  ll_catch();
}

static Sexpr_t ll_ros_policy_sym(Lamb &lamb, long long k, Sexpr_t env_exec)
{
  const char *s = k == L.pol_reliability ? "reliability" : k == L.pol_durability ? "durability" : k == L.pol_deadline ? "deadline"
                : k == L.pol_liveliness ? "liveliness" : k == L.pol_history ? "history" : k == L.pol_depth ? "depth"
                : k == L.pol_lifespan ? "lifespan" : "unknown";
  return lamb.mk_symbol(s, env_exec);
}

//! Build a 3- or 4-element list (tag id a [b]).
static Sexpr_t ll_ros_item(Lamb &lamb, const char *tag, LL_int32 id, Sexpr_t a, Sexpr_t b, bool four, Sexpr_t env_exec)
{
  Sexpr_t res = NIL;
  mop3_gc_frame({ rootstack.push(a); rootstack.push(b);
    Sexpr_t tail = four ? lamb.cons(b, NIL, env_exec) : NIL;
    rootstack.push(tail);
    tail = lamb.cons(a, tail, env_exec);
    rootstack.push(tail);
    Sexpr_t idv = lamb.mk_integer((LL_int64) id, env_exec);
    rootstack.push(idv);
    tail = lamb.cons(idv, tail, env_exec);
    rootstack.push(tail);
    res = lamb.cons(lamb.mk_symbol(tag, env_exec), tail, env_exec);
  });
  return res;
}

//! (%ros-wait node timeout-ms) -> list of what arrived, at most one item per entity:
//!   (msg id alist) (req id header alist) (resp id seq alist) (qos id policy)
Sexpr_t mop3_ros_wait(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-spin-once!");
  ll_try {
    ll_ros_drain();
    LLRosObj *n = ll_ros_obj(lamb, lamb.car(sexpr), LL_ROS_NODE, me);
    LL_int64 tmo = lamb.cadr(sexpr)->coerce_int64();
    std::vector<LLRosObj *> subs, clis, srvs, evs;
    for (LLRosObj *k : n->kids) {
      if (k->kind == LL_ROS_SUB) subs.push_back(k);
      else if (k->kind == LL_ROS_CLIENT) clis.push_back(k);
      else if (k->kind == LL_ROS_SERVICE) srvs.push_back(k);
      if (k->ev) evs.push_back(k);
    }
    if (subs.empty() && clis.empty() && srvs.empty() && evs.empty()) return NIL;
    size_t want[4] = { subs.size(), clis.size(), srvs.size(), evs.size() };
    if (!n->ws_init) {
      ll_ros_check(lamb, R.wait_set_init(n->ws, want[0], 0, 0, want[1], want[2], want[3], n->ctx, R.get_default_allocator()), me, "rcl_wait_set_init");
      n->ws_init = true;
    }
    else if (memcmp(want, n->ws_n, sizeof want) != 0)
      ll_ros_check(lamb, R.wait_set_resize(n->ws, want[0], 0, 0, want[1], want[2], want[3]), me, "rcl_wait_set_resize");
    memcpy(n->ws_n, want, sizeof want);
    ll_ros_check(lamb, R.wait_set_clear(n->ws), me, "rcl_wait_set_clear");
    for (auto *k : subs) ll_ros_check(lamb, R.wait_set_add_subscription(n->ws, k->h, nullptr), me, "rcl_wait_set_add_subscription");
    for (auto *k : clis) ll_ros_check(lamb, R.wait_set_add_client(n->ws, k->h, nullptr), me, "rcl_wait_set_add_client");
    for (auto *k : srvs) ll_ros_check(lamb, R.wait_set_add_service(n->ws, k->h, nullptr), me, "rcl_wait_set_add_service");
    for (auto *k : evs)  ll_ros_check(lamb, R.wait_set_add_event(n->ws, k->ev, nullptr), me, "rcl_wait_set_add_event");
    LLRet w = R.wait(n->ws, tmo < 0 ? -1 : tmo * 1000000LL);
    if (w == (LLRet) L.ret_timeout) return NIL;
    ll_ros_check(lamb, w, me, "rcl_wait");

    const void *const *rs = ll_at<const void *const *>(n->ws, L.ws_subs);
    const void *const *rc = ll_at<const void *const *>(n->ws, L.ws_clients);
    const void *const *rv = ll_at<const void *const *>(n->ws, L.ws_services);
    const void *const *re = ll_at<const void *const *>(n->ws, L.ws_events);
    Sexpr_t acc = NIL;
    std::vector<unsigned char> info((size_t) L.msginfo_sz), rid((size_t) L.reqid_sz), qstat((size_t) L.qstat_sz);
    for (size_t i = 0; i < subs.size(); i++) if (rs[i]) {
      LLRosMsg m(subs[i]->type->mm);
      LLRet r = R.take(subs[i]->h, m.p, info.data(), nullptr);
      if (r == (LLRet) L.ret_sub_take_failed) continue;
      ll_ros_check(lamb, r, me, "rcl_take");
      mop3_gc_frame({ rootstack.push(acc);
        Sexpr_t v = ll_ros_msg_to_scm(lamb, m.mm, m.p, env_exec, me);
        rootstack.push(v);
        acc = lamb.cons(ll_ros_item(lamb, "msg", subs[i]->id, v, NIL, false, env_exec), acc, env_exec);
      });
    }
    for (size_t i = 0; i < srvs.size(); i++) if (rv[i]) {
      LLRosMsg m(srvs[i]->type->req);
      LLRet r = R.take_request(srvs[i]->h, rid.data(), m.p);
      if (r == (LLRet) L.ret_service_take_failed) continue;
      ll_ros_check(lamb, r, me, "rcl_take_request");
      mop3_gc_frame({ rootstack.push(acc);
        Sexpr_t v = ll_ros_msg_to_scm(lamb, m.mm, m.p, env_exec, me);
        rootstack.push(v);
        Sexpr_t h = lamb.mk_bytevector((LL_int32) rid.size(), (Bytest_t) rid.data(), env_exec);
        rootstack.push(h);
        acc = lamb.cons(ll_ros_item(lamb, "req", srvs[i]->id, h, v, true, env_exec), acc, env_exec);
      });
    }
    for (size_t i = 0; i < clis.size(); i++) if (rc[i]) {
      LLRosMsg m(clis[i]->type->resp);
      LLRet r = R.take_response(clis[i]->h, rid.data(), m.p);
      if (r == (LLRet) L.ret_client_take_failed) continue;
      ll_ros_check(lamb, r, me, "rcl_take_response");
      long long seq = ll_at<long long>(rid.data(), L.reqid_seq);
      mop3_gc_frame({ rootstack.push(acc);
        Sexpr_t v = ll_ros_msg_to_scm(lamb, m.mm, m.p, env_exec, me);
        rootstack.push(v);
        Sexpr_t s = lamb.mk_integer((LL_int64) seq, env_exec);
        rootstack.push(s);
        acc = lamb.cons(ll_ros_item(lamb, "resp", clis[i]->id, s, v, true, env_exec), acc, env_exec);
      });
    }
    for (size_t i = 0; i < evs.size(); i++) if (re[i]) {
      LLRet r = R.take_event(evs[i]->ev, qstat.data());
      if (r != (LLRet) L.ret_ok) { ll_ros_errstr(); continue; }
      long long kind = (long long) ll_at<int>(qstat.data(), L.qstat_kind);
      mop3_gc_frame({ rootstack.push(acc);
        Sexpr_t pol = ll_ros_policy_sym(lamb, kind, env_exec);
        rootstack.push(pol);
        acc = lamb.cons(ll_ros_item(lamb, "qos", evs[i]->id, pol, NIL, false, env_exec), acc, env_exec);
      });
    }
    return acc;
  }
  ll_catch();
}

//! (%ros-destroy! obj) : finish now.  Destroying a node destroys its children.  Idempotent.
Sexpr_t mop3_ros_destroy(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-destroy!");
  (void) env_exec;
  ll_try {
    Sexpr_t c = lamb.car(sexpr);
    if (c->type() != Cell::T_CPP_HEAP || c->prechecked_cppobj_get_deleter() != &ll_ros_destroyer) throw lamb.mk_syserror("%s: not a ROS object", me);
    LLRosObj *o = (LLRosObj *) c->prechecked_cppobj_get_ptr();
    if (o->live && (o->kind == LL_ROS_NODE || o->node->live)) ll_ros_finish(o);
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%ros-drain!) -> number of collected ROS objects finished now
Sexpr_t mop3_ros_drain(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  (void) sexpr;
  return lamb.mk_integer((LL_int64) ll_ros_drain(), env_exec);
}

//! (%ros-stats) -> #(created finished freed order-violations live-nodes)
Sexpr_t mop3_ros_stats(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("%ros-stats");
  (void) sexpr;
  ll_try {
    const long long v[5] = { ll_ros_stat_created, ll_ros_stat_finished, ll_ros_stat_freed, ll_ros_stat_order, (long long) ll_ros_nodes.size() };
    Sexpr_t vec = lamb.mk_vector(5, NIL, env_exec);
    mop3_gc_frame({ rootstack.push(vec);
      for (int i = 0; i < 5; i++) lamb.vector_set_bang(vec, i, lamb.mk_integer((LL_int64) v[i], env_exec));
    });
    return vec;
  }
  ll_catch();
}

//! (%ros-message type) -> a default-valued alist of that message type
Sexpr_t mop3_ros_message(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-message");
  ll_try {
    ll_ros_need(lamb, me);
    std::string tn = ll_ros_str(lamb, lamb.car(sexpr), me, "the type");
    bool srv = tn.find("/srv/") != std::string::npos;
    LLRosType *t = ll_ros_type(lamb, tn, srv, me);
    if (!srv) { LLRosMsg m(t->mm); return ll_ros_msg_to_scm(lamb, m.mm, m.p, env_exec, me); }
    Sexpr_t res = NIL;
    mop3_gc_frame({
      LLRosMsg q(t->req), p(t->resp);
      Sexpr_t b = ll_ros_msg_to_scm(lamb, p.mm, p.p, env_exec, me);
      rootstack.push(b);
      Sexpr_t a = ll_ros_msg_to_scm(lamb, q.mm, q.p, env_exec, me);
      rootstack.push(a);
      res = lamb.cons(a, b, env_exec);
    });
    return res;
  }
  ll_catch();
}

static Sexpr_t ll_ros_fields(Lamb &lamb, LLRosMM mm, Sexpr_t env_exec)
{
  Sexpr_t acc = NIL;
  for (uint32_t k = mm.count(); k-- > 0; ) {
    LLRosMB mb{ mm.member(k) };
    mop3_gc_frame({ rootstack.push(acc);
      Sexpr_t ty;
      if (mb.type() == L.t_message) {
        LLRosMM s = mb.sub();
        std::string ns = s.ns();                                   //!< "sensor_msgs__msg" -> "sensor_msgs/msg"
        size_t u = ns.rfind("__");
        if (u != std::string::npos) ns = ns.substr(0, u) + "/" + ns.substr(u + 2);
        std::string full = ns + "/" + s.name();
        ty = lamb.mk_string((LL_int32) full.size(), full.c_str(), env_exec);
      }
      else ty = lamb.mk_symbol(ll_ros_tname(mb.type()), env_exec);
      rootstack.push(ty);
      const char *ak = !mb.is_array() ? "scalar" : mb.is_fixed() ? "fixed" : mb.is_bounded() ? "bounded" : "sequence";
      Sexpr_t bound = lamb.mk_integer((LL_int64) (mb.is_array() ? mb.array_size() : mb.strbound()), env_exec);
      rootstack.push(bound);
      Sexpr_t tail = lamb.cons(lamb.mk_symbol(ak, env_exec), lamb.cons(bound, NIL, env_exec), env_exec);
      rootstack.push(tail);
      tail = lamb.cons(ty, tail, env_exec);
      rootstack.push(tail);
      Sexpr_t row = lamb.cons(lamb.mk_symbol(mb.name(), env_exec), tail, env_exec);
      rootstack.push(row);
      acc = lamb.cons(row, acc, env_exec);
    });
  }
  return acc;
}

//! (%ros-type-fields type) -> ((name type kind bound) ...); for a service, (request-fields . response-fields)
Sexpr_t mop3_ros_type_fields(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-type-fields");
  ll_try {
    ll_ros_need(lamb, me);
    std::string tn = ll_ros_str(lamb, lamb.car(sexpr), me, "the type");
    bool srv = tn.find("/srv/") != std::string::npos;
    LLRosType *t = ll_ros_type(lamb, tn, srv, me);
    if (!srv) return ll_ros_fields(lamb, t->mm, env_exec);
    Sexpr_t res = NIL;
    mop3_gc_frame({
      Sexpr_t b = ll_ros_fields(lamb, t->resp, env_exec);
      rootstack.push(b);
      Sexpr_t a = ll_ros_fields(lamb, t->req, env_exec);
      rootstack.push(a);
      res = lamb.cons(a, b, env_exec);
    });
    return res;
  }
  ll_catch();
}

//! A rcutils_string_array_t as a list of strings.
static Sexpr_t ll_ros_strings(Lamb &lamb, const void *arr, Sexpr_t env_exec)
{
  size_t n = ll_at<size_t>(arr, L.sarr_size);
  char **d = ll_at<char **>(arr, L.sarr_data);
  Sexpr_t acc = NIL;
  for (size_t i = n; i-- > 0; ) {
    mop3_gc_frame({ rootstack.push(acc);
      Sexpr_t s = lamb.mk_string((LL_int32) strlen(d[i]), d[i], env_exec);
      acc = lamb.cons(s, acc, env_exec);
    });
  }
  return acc;
}

//! (%ros-graph node what) : what = topics | services -> ((name type ...) ...); nodes -> ((name . namespace) ...)
Sexpr_t mop3_ros_graph(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-graph");
  ll_try {
    LLRosObj *n = ll_ros_obj(lamb, lamb.car(sexpr), LL_ROS_NODE, me);
    std::string what = lamb.cadr(sexpr)->is_any_sym_atom() ? lamb.cadr(sexpr)->any_sym_get_chars() : "";
    LLRosAlloc al = R.get_default_allocator();
    Sexpr_t acc = NIL;
    if (what == "nodes") {
      std::vector<unsigned char> names((size_t) L.sarr_sz), nss((size_t) L.sarr_sz);
      ll_ros_check(lamb, R.get_node_names(n->h, al, names.data(), nss.data()), me, "rcl_get_node_names");
      try {
        mop3_gc_frame({
          Sexpr_t a = ll_ros_strings(lamb, names.data(), env_exec);
          rootstack.push(a);
          Sexpr_t b = ll_ros_strings(lamb, nss.data(), env_exec);
          rootstack.push(b);
          for (Sexpr_t p = a, q = b; p != NIL && q != NIL; p = lamb.cdr(p), q = lamb.cdr(q)) {
            mop3_gc_frame({ rootstack.push(acc);
              acc = lamb.cons(lamb.cons(lamb.car(p), lamb.car(q), env_exec), acc, env_exec);
            });
          }
        });
      }
      catch (...) { R.string_array_fini(names.data()); R.string_array_fini(nss.data()); throw; }
      R.string_array_fini(names.data()); R.string_array_fini(nss.data());
      return acc;
    }
    if (what != "topics" && what != "services") throw lamb.mk_syserror("%s: what is topics, services or nodes", me);
    std::vector<unsigned char> nat((size_t) L.nat_sz);
    LLRet r = what == "topics" ? R.get_topic_names_and_types(n->h, &al, false, nat.data())
                               : R.get_service_names_and_types(n->h, &al, nat.data());
    ll_ros_check(lamb, r, me, "reading the ROS graph");
    try {
      const void *names = nat.data() + L.nat_names;
      const unsigned char *types = ll_at<const unsigned char *>(nat.data(), L.nat_types);
      size_t cnt = ll_at<size_t>(names, L.sarr_size);
      char **nm = ll_at<char **>(names, L.sarr_data);
      for (size_t i = cnt; i-- > 0; ) {
        mop3_gc_frame({ rootstack.push(acc);
          Sexpr_t ts = ll_ros_strings(lamb, types + i * (size_t) L.sarr_sz, env_exec);
          rootstack.push(ts);
          Sexpr_t s = lamb.mk_string((LL_int32) strlen(nm[i]), nm[i], env_exec);
          rootstack.push(s);
          acc = lamb.cons(lamb.cons(s, ts, env_exec), acc, env_exec);
        });
      }
    }
    catch (...) { R.names_and_types_fini(nat.data()); throw; }
    R.names_and_types_fini(nat.data());
    return acc;
  }
  ll_catch();
}

//! (%ros-now) -> (sec . nanosec), system time
Sexpr_t mop3_ros_now(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("ros-now");
  (void) sexpr;
  ll_try {
    ll_ros_need(lamb, me);
    long long ns = 0;
    ll_ros_check(lamb, R.system_time_now(&ns), me, "rcutils_system_time_now");
    Sexpr_t res = NIL;
    mop3_gc_frame({
      Sexpr_t s = lamb.mk_integer((LL_int64) (ns / 1000000000LL), env_exec);
      rootstack.push(s);
      Sexpr_t f = lamb.mk_integer((LL_int64) (ns % 1000000000LL), env_exec);
      rootstack.push(f);
      res = lamb.cons(s, f, env_exec);
    });
    return res;
  }
  ll_catch();
}

Sexpr_t Ros_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::Ros_install_mop3()");
  ll_try {
    static const struct { Lamb::Mop3st_t func; const char *name; } procs[] = {
      { mop3_ros_available,     "%ros-available?" },
      { mop3_ros_status,        "%ros-status" },
      { mop3_ros_node,          "%ros-node" },
      { mop3_ros_publisher,     "%ros-publisher" },
      { mop3_ros_subscription,  "%ros-subscription" },
      { mop3_ros_client,        "%ros-client" },
      { mop3_ros_service,       "%ros-service" },
      { mop3_ros_id,            "%ros-id" },
      { mop3_ros_publish,       "%ros-publish!" },
      { mop3_ros_send_request,  "%ros-send-request" },
      { mop3_ros_respond,       "%ros-respond" },
      { mop3_ros_service_ready, "%ros-service-ready?" },
      { mop3_ros_count,         "%ros-count" },
      { mop3_ros_wait,          "%ros-wait" },
      { mop3_ros_destroy,       "%ros-destroy!" },
      { mop3_ros_drain,         "%ros-drain!" },
      { mop3_ros_stats,         "%ros-stats" },
      { mop3_ros_message,       "%ros-message" },
      { mop3_ros_type_fields,   "%ros-type-fields" },
      { mop3_ros_graph,         "%ros-graph" },
      { mop3_ros_now,           "%ros-now" },
    };
    Sexpr_t env_target = lamb.car(sexpr);
    for (const auto &p : procs) {
      Sexpr_t proc = lamb.mk_Mop3_procst_t(p.func, env_exec);
      mop3_gc_frame({ rootstack.push(proc);
        Sexpr_t sym = lamb.mk_symbol(p.name, env_exec);
        lamb.dict_bind_bang(env_target, sym, proc, env_exec);
      });
    }
    return NIL;
  }
  ll_catch();
}

#endif  // __linux__ && LL_POSIX, not WebAssembly
