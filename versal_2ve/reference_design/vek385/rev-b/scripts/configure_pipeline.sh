#!/bin/bash
#
# Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0
#

FMC="${FMC:-96716A}"

for arg in "$@"; do
  case "$arg" in
    FMC=*) FMC="${arg#FMC=}" ;;
  esac
done

if [[ "$FMC" != "96716A" && "$FMC" != "9296A" ]]; then
  echo "ERROR: Unsupported FMC card: $FMC (use 96716A or 9296A)"
  exit 1
fi

echo "Configuring pipeline for FMC=$FMC"

if [ "$FMC" = "96716A" ]; then
  echo 1 > /sys/module/visp_lilo/parameters/fmc_id
else
  echo 0 > /sys/module/visp_lilo/parameters/fmc_id
fi

echo "Do sensor configuration"

if [ "$FMC" = "96716A" ]; then
  SENSOR_ID_0=2; SENSOR_ID_1=3; SENSOR_ID_2=4; SENSOR_ID_3=5
  HW_MCM=1
else
  SENSOR_ID_0=2; SENSOR_ID_1=3; SENSOR_ID_2=6; SENSOR_ID_3=7
  HW_MCM=0
fi

echo 0 sensor_id=$SENSOR_ID_0 > /proc/vsi/isp_subdev0
echo 0 sensor=ox03f10 > /proc/vsi/isp_subdev0
[ "$HW_MCM" -eq 1 ] && echo 0 hw_mcm=1 > /proc/vsi/isp_subdev0
echo 0 vc_id=0 > /proc/vsi/isp_subdev0
echo 0 calib=/usr/share/Tuning_files/OX03F10/OX03F10_v1.0.json  > /proc/vsi/isp_subdev0
echo 0 auto_json=/usr/share/Tuning_files/OX03F10/auto_OX03F10_v1.0.json > /proc/vsi/isp_subdev0
echo 0 manu_json=/usr/share/Tuning_files/OX03F10/manual_OX03F10_v1.0.json  > /proc/vsi/isp_subdev0
sleep 1

echo 0 sensor_id=$SENSOR_ID_1 > /proc/vsi/isp_subdev1
echo 0 sensor=ox03f10 > /proc/vsi/isp_subdev1
[ "$HW_MCM" -eq 1 ] && echo 0 hw_mcm=1 > /proc/vsi/isp_subdev1
echo 0 vc_id=1 > /proc/vsi/isp_subdev1
echo 0 calib=/usr/share/Tuning_files/OX03F10/OX03F10_v1.0.json  > /proc/vsi/isp_subdev1
echo 0 auto_json=/usr/share/Tuning_files/OX03F10/auto_OX03F10_v1.0.json > /proc/vsi/isp_subdev1
echo 0 manu_json=/usr/share/Tuning_files/OX03F10/manual_OX03F10_v1.0.json  > /proc/vsi/isp_subdev1
sleep 1

echo 0 sensor_id=$SENSOR_ID_2 > /proc/vsi/isp_subdev2
echo 0 sensor=ox03f10 > /proc/vsi/isp_subdev2
[ "$HW_MCM" -eq 1 ] && echo 0 hw_mcm=1 > /proc/vsi/isp_subdev2
echo 0 vc_id=0 > /proc/vsi/isp_subdev2
echo 0 calib=/usr/share/Tuning_files/OX03F10/OX03F10_v1.0.json  > /proc/vsi/isp_subdev2
echo 0 auto_json=/usr/share/Tuning_files/OX03F10/auto_OX03F10_v1.0.json > /proc/vsi/isp_subdev2
echo 0 manu_json=/usr/share/Tuning_files/OX03F10/manual_OX03F10_v1.0.json  > /proc/vsi/isp_subdev2
sleep 1

echo 0 sensor_id=$SENSOR_ID_3 > /proc/vsi/isp_subdev3
echo 0 sensor=ox03f10 > /proc/vsi/isp_subdev3
[ "$HW_MCM" -eq 1 ] && echo 0 hw_mcm=1 > /proc/vsi/isp_subdev3
echo 0 vc_id=1 > /proc/vsi/isp_subdev3
echo 0 calib=/usr/share/Tuning_files/OX03F10/OX03F10_v1.0.json  > /proc/vsi/isp_subdev3
echo 0 auto_json=/usr/share/Tuning_files/OX03F10/auto_OX03F10_v1.0.json > /proc/vsi/isp_subdev3
echo 0 manu_json=/usr/share/Tuning_files/OX03F10/manual_OX03F10_v1.0.json  > /proc/vsi/isp_subdev3
sleep 1

isp_media_server &


sleep 5

BETA_VAL_0=4194304; BETA_VAL_1=4194304; BETA_VAL_2=4194304; BETA_VAL_3=4194304

FPS=30
MEDIA_NODE=media0
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.0\":0 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.0\":1 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.0\":2 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"b00a0000.preprocess_accel\":0 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"b00a0000.preprocess_accel\":1 [fmt:RGBA8888_1X32/640x640@1/${FPS}  field:none]"

V4L_SUBDEV=1
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_1=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_2=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_3=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_1=$BETA_VAL_0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_2=$BETA_VAL_0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_3=$BETA_VAL_0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_int8_out_ibits=8

dmesg -n 4 && media-ctl -p -d /dev/$MEDIA_NODE

v4l2-ctl -d /dev/video1 --list-formats-ext


MEDIA_NODE=media1
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.1\":0 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.1\":1 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.1\":2 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"b00b0000.preprocess_accel\":0 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"b00b0000.preprocess_accel\":1 [fmt:RGBA8888_1X32/640x640@1/${FPS}  field:none]"

V4L_SUBDEV=3
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_1=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_2=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_3=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_1=$BETA_VAL_1
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_2=$BETA_VAL_1
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_3=$BETA_VAL_1
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_int8_out_ibits=8


dmesg -n 4 && media-ctl -p -d /dev/$MEDIA_NODE

v4l2-ctl -d /dev/video3 --list-formats-ext

###### media-2
MEDIA_NODE=media2
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.2\":0 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.2\":1 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.2\":2 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"

media-ctl -d /dev/$MEDIA_NODE -V "\"b00c0000.preprocess_accel\":0 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"b00c0000.preprocess_accel\":1 [fmt:RGBA8888_1X32/640x640@1/${FPS}  field:none]"

V4L_SUBDEV=5
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_1=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_2=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_3=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_1=$BETA_VAL_2
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_2=$BETA_VAL_2
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_3=$BETA_VAL_2
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_int8_out_ibits=8


dmesg -n 4 && media-ctl -p -d /dev/$MEDIA_NODE

v4l2-ctl -d /dev/video5 --list-formats-ext

#### media-3
MEDIA_NODE=media3
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.3\":0 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.3\":1 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"visp-isp-subdev-lilo.3\":2 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"b00d0000.preprocess_accel\":0 [fmt:RBG888_1X24/1920x1080@1/${FPS}  field:none]"
media-ctl -d /dev/$MEDIA_NODE -V "\"b00d0000.preprocess_accel\":1 [fmt:RGBA8888_1X32/640x640@1/${FPS}  field:none]"

V4L_SUBDEV=7
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_1=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_2=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_alpha_3=0
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_1=$BETA_VAL_3
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_2=$BETA_VAL_3
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_param_beta_3=$BETA_VAL_3
v4l2-ctl -d "/dev/v4l-subdev${V4L_SUBDEV}" --set-ctrl=preprocess_int8_out_ibits=8

dmesg -n 4 && media-ctl -p -d /dev/$MEDIA_NODE

v4l2-ctl -d /dev/video7 --list-formats-ext
