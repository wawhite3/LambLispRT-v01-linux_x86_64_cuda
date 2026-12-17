;;; ros-cdr-types.scm -- ROS 2 message schemas for the [P331] CDR codec.
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-07 22:49:41
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; GENERATED -- do not edit.  w3_ai_scripts/ros_wire/make_fixtures.sh regenerates it
;;; from an installed ROS 2, by reading get_fields_and_field_types() off each message
;;; class.  Produced from ROS 2 jazzy.
;;;
;;; Each row is (name type kind bound) -- the SAME shape (ros-type-fields ...) returns
;;; from the run-time binding [P330], so one schema drives both routes.
;;;   kind   scalar | fixed | bounded | sequence
;;;   bound  the array size, the sequence bound, or a string upper bound; else 0
;;;
;;; A TYPE CAN DIFFER BETWEEN DISTROS UNDER ONE NAME: Jazzy's sensor_msgs/msg/Range has a
;;; seventh member, `variance`, that Humble's lacks (P330 Ph0).  So this file states the
;;; distro it came from, and a mismatch is a fact about the peer, not a codec fault.


;;; REFUSE EARLY AND BY NAME.  Every line below calls `ros-cdr-type!`, which lives in ros-cdr.scm.
;;; Loaded without it, each of the ~40 forms raises its own unbound-key error and `load` reports it
;;; and CONTINUES -- so the caller gets a screen of noise, no registered types, and a failure that
;;; surfaces much later as an encode of an unknown type.  Measured 2026-12-10: it surfaced as
;;; "the Zenoh session did not open", three stages away from the cause.
(if (not (defined? 'ros-cdr-type!))
    (error "ros-cdr-types.scm: load ros-cdr.scm first -- ros-cdr-type! is not defined"))

(ros-cdr-type! "std_msgs/msg/Bool"
  (quote ((data bool scalar 0))))
(ros-cdr-type! "std_msgs/msg/Byte"
  (quote ((data byte scalar 0))))
(ros-cdr-type! "std_msgs/msg/Char"
  (quote ((data uint8 scalar 0))))
(ros-cdr-type! "std_msgs/msg/Int8"
  (quote ((data int8 scalar 0))))
(ros-cdr-type! "std_msgs/msg/UInt8"
  (quote ((data uint8 scalar 0))))
(ros-cdr-type! "std_msgs/msg/Int16"
  (quote ((data int16 scalar 0))))
(ros-cdr-type! "std_msgs/msg/UInt16"
  (quote ((data uint16 scalar 0))))
(ros-cdr-type! "std_msgs/msg/Int32"
  (quote ((data int32 scalar 0))))
(ros-cdr-type! "std_msgs/msg/UInt32"
  (quote ((data uint32 scalar 0))))
(ros-cdr-type! "std_msgs/msg/Int64"
  (quote ((data int64 scalar 0))))
(ros-cdr-type! "std_msgs/msg/UInt64"
  (quote ((data uint64 scalar 0))))
(ros-cdr-type! "std_msgs/msg/Float32"
  (quote ((data float32 scalar 0))))
(ros-cdr-type! "std_msgs/msg/Float64"
  (quote ((data float64 scalar 0))))
(ros-cdr-type! "std_msgs/msg/Empty"
  (quote ()))
(ros-cdr-type! "std_msgs/msg/String"
  (quote ((data string scalar 0))))
(ros-cdr-type! "builtin_interfaces/msg/Time"
  (quote ((sec int32 scalar 0)
          (nanosec uint32 scalar 0))))
(ros-cdr-type! "std_msgs/msg/Header"
  (quote ((stamp "builtin_interfaces/msg/Time" scalar 0)
          (frame_id string scalar 0))))
(ros-cdr-type! "sensor_msgs/msg/Range"
  (quote ((header "std_msgs/msg/Header" scalar 0)
          (radiation_type uint8 scalar 0)
          (field_of_view float32 scalar 0)
          (min_range float32 scalar 0)
          (max_range float32 scalar 0)
          (range float32 scalar 0)
          (variance float32 scalar 0))))
(ros-cdr-type! "builtin_interfaces/msg/Duration"
  (quote ((sec int32 scalar 0)
          (nanosec uint32 scalar 0))))
(ros-cdr-type! "std_msgs/msg/MultiArrayDimension"
  (quote ((label string scalar 0)
          (size uint32 scalar 0)
          (stride uint32 scalar 0))))
(ros-cdr-type! "geometry_msgs/msg/Vector3"
  (quote ((x float64 scalar 0)
          (y float64 scalar 0)
          (z float64 scalar 0))))
(ros-cdr-type! "geometry_msgs/msg/Twist"
  (quote ((linear "geometry_msgs/msg/Vector3" scalar 0)
          (angular "geometry_msgs/msg/Vector3" scalar 0))))
(ros-cdr-type! "geometry_msgs/msg/Quaternion"
  (quote ((x float64 scalar 0)
          (y float64 scalar 0)
          (z float64 scalar 0)
          (w float64 scalar 0))))
(ros-cdr-type! "geometry_msgs/msg/Point"
  (quote ((x float64 scalar 0)
          (y float64 scalar 0)
          (z float64 scalar 0))))
(ros-cdr-type! "geometry_msgs/msg/Pose"
  (quote ((position "geometry_msgs/msg/Point" scalar 0)
          (orientation "geometry_msgs/msg/Quaternion" scalar 0))))
(ros-cdr-type! "geometry_msgs/msg/PoseStamped"
  (quote ((header "std_msgs/msg/Header" scalar 0)
          (pose "geometry_msgs/msg/Pose" scalar 0))))
(ros-cdr-type! "sensor_msgs/msg/Imu"
  (quote ((header "std_msgs/msg/Header" scalar 0)
          (orientation "geometry_msgs/msg/Quaternion" scalar 0)
          (orientation_covariance float64 fixed 9)
          (angular_velocity "geometry_msgs/msg/Vector3" scalar 0)
          (angular_velocity_covariance float64 fixed 9)
          (linear_acceleration "geometry_msgs/msg/Vector3" scalar 0)
          (linear_acceleration_covariance float64 fixed 9))))
(ros-cdr-type! "rcl_interfaces/msg/ParameterValue"
  (quote ((type uint8 scalar 0)
          (bool_value bool scalar 0)
          (integer_value int64 scalar 0)
          (double_value float64 scalar 0)
          (string_value string scalar 0)
          (byte_array_value byte sequence 0)
          (bool_array_value bool sequence 0)
          (integer_array_value int64 sequence 0)
          (double_array_value float64 sequence 0)
          (string_array_value string sequence 0))))
(ros-cdr-type! "std_msgs/msg/MultiArrayLayout"
  (quote ((dim "std_msgs/msg/MultiArrayDimension" sequence 0)
          (data_offset uint32 scalar 0))))
(ros-cdr-type! "std_msgs/msg/ByteMultiArray"
  (quote ((layout "std_msgs/msg/MultiArrayLayout" scalar 0)
          (data byte sequence 0))))
(ros-cdr-type! "std_msgs/msg/Int8MultiArray"
  (quote ((layout "std_msgs/msg/MultiArrayLayout" scalar 0)
          (data int8 sequence 0))))
(ros-cdr-type! "std_msgs/msg/UInt16MultiArray"
  (quote ((layout "std_msgs/msg/MultiArrayLayout" scalar 0)
          (data uint16 sequence 0))))
(ros-cdr-type! "std_msgs/msg/Int64MultiArray"
  (quote ((layout "std_msgs/msg/MultiArrayLayout" scalar 0)
          (data int64 sequence 0))))
(ros-cdr-type! "std_msgs/msg/Float64MultiArray"
  (quote ((layout "std_msgs/msg/MultiArrayLayout" scalar 0)
          (data float64 sequence 0))))
(ros-cdr-type! "geometry_msgs/msg/PoseArray"
  (quote ((header "std_msgs/msg/Header" scalar 0)
          (poses "geometry_msgs/msg/Pose" sequence 0))))
(ros-cdr-type! "std_msgs/msg/Float32MultiArray"
  (quote ((layout "std_msgs/msg/MultiArrayLayout" scalar 0)
          (data float32 sequence 0))))
(ros-cdr-type! "sensor_msgs/msg/Image"
  (quote ((header "std_msgs/msg/Header" scalar 0)
          (height uint32 scalar 0)
          (width uint32 scalar 0)
          (encoding string scalar 0)
          (is_bigendian uint8 scalar 0)
          (step uint32 scalar 0)
          (data uint8 sequence 0))))
(ros-cdr-type! "sensor_msgs/msg/JointState"
  (quote ((header "std_msgs/msg/Header" scalar 0)
          (name string sequence 0)
          (position float64 sequence 0)
          (velocity float64 sequence 0)
          (effort float64 sequence 0))))
(ros-cdr-type! "sensor_msgs/msg/PointField"
  (quote ((name string scalar 0)
          (offset uint32 scalar 0)
          (datatype uint8 scalar 0)
          (count uint32 scalar 0))))
(ros-cdr-type! "sensor_msgs/msg/PointCloud2"
  (quote ((header "std_msgs/msg/Header" scalar 0)
          (height uint32 scalar 0)
          (width uint32 scalar 0)
          (fields "sensor_msgs/msg/PointField" sequence 0)
          (is_bigendian bool scalar 0)
          (point_step uint32 scalar 0)
          (row_step uint32 scalar 0)
          (data uint8 sequence 0)
          (is_dense bool scalar 0))))

