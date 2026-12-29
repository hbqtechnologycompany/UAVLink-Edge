set(EKF px4/modules/ekf2/EKF)
set(LIB px4/lib)

set(srcs
    ${EKF}/control.cpp ${EKF}/covariance.cpp ${EKF}/ekf.cpp ${EKF}/ekf_helper.cpp
    ${EKF}/estimator_interface.cpp ${EKF}/height_control.cpp ${EKF}/velocity_fusion.cpp
    ${EKF}/position_fusion.cpp ${EKF}/yaw_fusion.cpp
    ${EKF}/imu_down_sampler/imu_down_sampler.cpp
    ${EKF}/output_predictor/output_predictor.cpp
    ${EKF}/aid_sources/fake_height_control.cpp ${EKF}/aid_sources/fake_pos_control.cpp
    ${EKF}/aid_sources/ZeroGyroUpdate.cpp ${EKF}/aid_sources/ZeroVelocityUpdate.cpp
    ${EKF}/aid_sources/barometer/baro_height_control.cpp
    ${EKF}/aid_sources/magnetometer/mag_control.cpp ${EKF}/aid_sources/magnetometer/mag_fusion.cpp
    ${EKF}/aid_sources/gravity/gravity_fusion.cpp
    ${LIB}/geo/geo.cpp
    ${LIB}/lat_lon_alt/lat_lon_alt.cpp
    ${LIB}/world_magnetic_model/geo_mag_declination.cpp
    ${LIB}/atmosphere/atmosphere.cpp
    ${LIB}/ringbuffer/Ringbuffer.cpp)

# Bias estimator: ten file thay doi theo ban PX4 nen lay ca thu muc (bo test).
file(GLOB bias_srcs ${EKF}/bias_estimator/*.cpp)
list(FILTER bias_srcs EXCLUDE REGEX "[Tt]est")
list(APPEND srcs ${bias_srcs})

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS shim px4 px4/lib px4/lib/matrix ${EKF} ${EKF}/python)

# Cac tuy chon EKF2 (tuong duong Kconfig cua PX4). PUBLIC vi layout class Ekf phu thuoc vao chung.
target_compile_definitions(${COMPONENT_LIB} PUBLIC
    MODULE_NAME="ekf2"
    CONFIG_EKF2_BAROMETER=1
    CONFIG_EKF2_MAGNETOMETER=1
    CONFIG_EKF2_GRAVITY_FUSION=1)
# Khong co GPS: CONFIG_EKF2_GNSS tat, ma GNSS va yaw_estimator khong duoc chep vao.

# PX4 cung cap cac hang so nay cho moi file; o day ep include cho ca ben dung thu vien.
target_compile_options(${COMPONENT_LIB} PUBLIC "$<$<COMPILE_LANGUAGE:C,CXX>:SHELL:-include px4_platform_common/defines.h>")

# Ma ben thu ba: khong bien canh bao thanh loi.
target_compile_options(${COMPONENT_LIB} PRIVATE -fno-associative-math -w)
