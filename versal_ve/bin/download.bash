#! /bin/bash

# Copyright (C) 2024 Advanced Micro Devices, Inc.

# this script will download from xilinx.com all the necessary materials
# first argument is the name of the materials to download


src=$1

vitis_top=$(dirname $( dirname $( realpath "${BASH_SOURCE[0]}" ) ) )

declare -A deliverables=(
[vitis_ai_V6.4_VAI_NPU_SW.tgz]="                                a5b867cc275fa4d33628c686a3b14a27 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VAI_NPU_SW.tgz"

[vitis_ai_V6.4_NPU_TAIL_YOLO_V5.tgz]="                          c22a4be8e1cdb43d5aa98f57acc038eb https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_NPU_TAIL_YOLO_V5.tgz"
[vitis_ai_V6.4_NPU_TAIL_YOLO_V7.tgz]="                          c9c47b7d1b68a44bcee9da7f2e087839 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_NPU_TAIL_YOLO_V7.tgz"
[vitis_ai_V6.4_NPU_TAIL_YOLO_V8.tgz]="                          0a1c52bbc7600265fe33f0fbc226a9d1 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_NPU_TAIL_YOLO_V8.tgz"
[vitis_ai_V6.4_NPU_TAIL_YOLO_X.tgz]="                           c24cd829644ada28eeef1628517455f8 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_NPU_TAIL_YOLO_X.tgz"

[vitis_ai_V6.4_VC1902_NPU_IP_1103.tgz]="                        eeee1778f57cbd10912e7173d08df993 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VC1902_NPU_IP_1103.tgz"
[vitis_ai_V6.4_VC1902_NPU_IP_1106.tgz]="                        fd218e6524b08821e256cc599a4cd0d7 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VC1902_NPU_IP_1106.tgz"
[vitis_ai_V6.4_VC1902_NPU_IP_1109.tgz]="                        ea082bbc5a55eac6382a2e4825845a81 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VC1902_NPU_IP_1109.tgz"
[vitis_ai_V6.4_VC1902_NPU_IP_3109.tgz]="                        72aea2a3b190ae0c1ae1aa3d925e509b https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VC1902_NPU_IP_3109.tgz"
[vitis_ai_V6.4_VC1902_NPU_IP_3206.tgz]="                        3d1e3200aaa07aac6a749a6f7e996fd0 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VC1902_NPU_IP_3206.tgz"
[vitis_ai_V6.4_VC1902_NPU_IP_3208.tgz]="                        794ec30efec163733a32f378b136ba37 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VC1902_NPU_IP_3208.tgz"
[vitis_ai_V6.4_VC1902_NPU_IP_3305.tgz]="                        56f487787e87e7bd09b3580a29d97d89 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VC1902_NPU_IP_3305.tgz"


[vitis_ai_V6.4_VR1602_NPU_IP_1103.tgz]="                        4e6e7d500ed0ee48602d96564b1199df https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VR1602_NPU_IP_1103.tgz"
[vitis_ai_V6.4_VR1602_NPU_IP_1106.tgz]="                        303561b6784a4bb11480c246a84a002d https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VR1602_NPU_IP_1106.tgz"
[vitis_ai_V6.4_VR1602_NPU_IP_1109.tgz]="                        816ac3984cd34dcc85eec3d8cd6559db https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VR1602_NPU_IP_1109.tgz"
[vitis_ai_V6.4_VR1602_NPU_IP_3105.tgz]="                        6ecfc2d67024fb0380a022992a88b3bf https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VR1602_NPU_IP_3105.tgz"

[vitis_ai_V6.4_VE2202_NPU_IP_O05_A024_M1.tgz]="                 675295e9a8e707234f5e9db493892cd4 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2202_NPU_IP_O05_A024_M1.tgz"
[vitis_ai_V6.4_VE2302_NPU_IP_O00_A016_M1.tgz]="                 b72e96c695884227645e530fe4185c6e https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2302_NPU_IP_O00_A016_M1.tgz"
[vitis_ai_V6.4_VE2302_NPU_IP_O00_A032_M1.tgz]="                 99da0d4c4c8b0c5fdd957bd717e56aeb https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2302_NPU_IP_O00_A032_M1.tgz"

[vitis_ai_V6.4_VE2602_NPU_IP_O00_A064_M1.tgz]="                 c3b14919728aeb128c02c4f9608d5333 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2602_NPU_IP_O00_A064_M1.tgz"
[vitis_ai_V6.4_VE2602_NPU_IP_O00_A152_M1.tgz]="                 5510fc138481f771fc5184205b8ded5f https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2602_NPU_IP_O00_A152_M1.tgz"
[vitis_ai_V6.4_VE2602_NPU_IP_O00_A152_M3.tgz]="                 eaffb33bb3a2ea01ff16bda4859c45ed https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2602_NPU_IP_O00_A152_M3.tgz"

[vitis_ai_V6.4_VE2802_NPU_IP_O00_A128_M1.tgz]="                 dc3391eb55a53de523035f0ee2d93737 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O00_A128_M1.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O00_A128_M3.tgz]="                 fd6f8b3f51f0e31453ea0c97cd33ad43 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O00_A128_M3.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O00_A160_M3.tgz]="                 fb41b9498fd27d31f3def07e9537a330 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O00_A160_M3.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O00_A192_M3.tgz]="                 b06131c87c402a16f9714a5d2b9bbd86 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O00_A192_M3.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O00_A304_M1.tgz]="                 fbb97cac08df8044286e05c3510f1433 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O00_A304_M1.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O00_A304_M3.tgz]="                 86e8ac63c1d3918046391ae68fe19ccf https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O00_A304_M3.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O00_A304_M3_generic.tgz]="         aaadb7510271c8c08bddb71cdef558bd https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O00_A304_M3_generic.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O16_A080_M3.tgz]="                 9554d0ee8c8026dacf49ad35067a5acb https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O16_A080_M3.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O16_A128_M3.tgz]="                 54433b2866a94be75466f245afbcbc2a https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O16_A128_M3.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O20_A048_M3.tgz]="                 a7a4f1ab3aeb16b5857ca4024e01ae5f https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O20_A048_M3.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O24_A064_M1.tgz]="                 1ddc5553977a606567febd9251c6eb38 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O24_A064_M1.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O24_A064_M3.tgz]="                 5f83d6263b5142c4affb9b12cba5d3f8 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O24_A064_M3.tgz"
[vitis_ai_V6.4_VE2802_NPU_IP_O24_A112_M3.tgz]="                 cbad2c35d8a1769c10b247116306d05e https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_VE2802_NPU_IP_O24_A112_M3.tgz"

[vitis_ai_V6.4_ZU_NPU_IP_1101_BRAM.tgz]="                       e31b49d47dd6ee9967d84173e0dab2bc https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1101_BRAM.tgz"
[vitis_ai_V6.4_ZU_NPU_IP_1101_URAM.tgz]="                       c4ea2a050d77b4090c25ebfa5654467e https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1101_URAM.tgz"
[vitis_ai_V6.4_ZU_NPU_IP_1102_SMALL.tgz]="                      41f5e58f9816acad3e72f3dc2aafd7e3 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1102_SMALL.tgz"
[vitis_ai_V6.4_ZU_NPU_IP_1102.tgz]="                            210b13f2106a479b919ddd9b781aa2b6 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1102.tgz"
[vitis_ai_V6.4_ZU_NPU_IP_1103.tgz]="                            e1771c16fd17698c8c520ddeee678ddc https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1103.tgz"
[vitis_ai_V6.4_ZU_NPU_IP_1104.tgz]="                            d6534c50b6260057d4588bc9687c9e66 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1104.tgz"
[vitis_ai_V6.4_ZU_NPU_IP_1106.tgz]="                            a0ad000d8e57042d9b13e819353e0557 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1106.tgz"
[vitis_ai_V6.4_ZU_NPU_IP_1108.tgz]="                            0676b0491be5aaa43b484d83909910c2 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1108.tgz"
[vitis_ai_V6.4_ZU_NPU_IP_1109.tgz]="                            cb11ed70272274d5b116599a1eaf79f1 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1109.tgz"
[vitis_ai_V6.4_ZU_NPU_IP_1112.tgz]="                            a782f4747922a38831482d2d501cb329 https://download.amd.com/opendownload/VitisAI/6.4/vitis_ai_V6.4_ZU_NPU_IP_1112.tgz"

[docker_vai_npu_image_V5.1_u2404.7bd5c332e6ea.tgz]="            edc1d16d12f752f86ef63891735e76df https://download.amd.com/opendownload/VitisAI/5.1/docker_vai_npu_image_V5.1_u2404.7bd5c332e6ea.tgz"


[aianalyzer-1.7.0.-py3-none-any.whl]="                          f148b89e6321a1416d006a9674f79524 https://download.amd.com/opendownload/VitisAI/6.2/aianalyzer-1.7.0.dev20260130181427+g301504b8-py3-none-any.whl"

[vitis_ai_library_r1.4.0_images.tar.gz]="                       b49daf9498431ce2016920b97f6e9b82 https://www.xilinx.com/bin/public/openDownload?filename=vitis_ai_library_r1.4.0_images.tar.gz"
[tf_mlperf_ssdresnet34_3.5.zip]="                               06c1777b3092062f4ff2e56b2418c2db https://www.xilinx.com/bin/public/openDownload?filename=tf_mlperf_ssdresnet34_3.5.zip"
)

get_hash() { echo $1 ; }
get_link() { echo $2 ; }

[ -f $vitis_top/bin/extra_download.bash ] && . $vitis_top/bin/extra_download.bash

links=$( get_link ${deliverables[$src]} )
md5sum=$( get_hash ${deliverables[$src]} )

if [ "$links" = "" ]
then
  echo "ERROR $src package is not found in the list of deliverables." >&2
  exit 1
fi

if [ "${links:0:4}" = "http" ]
then
  [ "$2" = "-n" ] && echo "$links" && exit 0

  if ! wget -O $src "$links"
  then
    echo "ERROR downloading $src file from $links fails" >&2 && exit 1
  fi
else
  if [ "$USE_DOWNLOAD_DIR" != "" ]
  then
    links=$USE_DOWNLOAD_DIR/$( basename $links )
  fi
  [ "$2" = "-n" ] && echo "$links" && exit 0

  if [ "$2" = "--symlink" ]
  then
    local_link=${links/*:}
    [ -e "$local_link" ] && ln -fs $local_link $src && exit 0
  fi

  if ! rsync -LP "$links" ./$src
  then
    echo "ERROR getting $src file from $links fails" >&2 && exit 1
  fi
fi

[ "$md5sum" = "AUTO" ] && echo "OK: download file from $links" && exit 0

cur_md5sum=$( md5sum "$src" | awk ' { print $1 } ' )
if [ "$md5sum" != "$cur_md5sum" ]
then
  echo "ERROR: download file has wrong md5sum, removing it." >&2
  rm -f "$src"
  exit 1
fi

echo "OK: downloaded file has the correct md5sum: $md5sum"
exit 0
