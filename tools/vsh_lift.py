#!/usr/bin/env python3
"""Lift the next retail 4.93 VSH startup functions to native C++."""
import argparse
import hashlib
import multiprocessing
import os
import pickle
from collections import deque
from pathlib import Path
import re
import struct
import sys
import zlib

from vsh_audit import EXPORTS, Image, VSH_SHA256, libraries
from vsh_modules import BOOT_UTILITY, BOOT_UTILITY_SHA256, boot_utility_layout, ds_relocations

RANGES = (
    (0x010200, 0x01022C),  # Dispatch executable constructors.
    (0x010390, 0x01050C),  # Startup after libc returns.
    (0x0105A8, 0x010618),  # Optional pre-constructor hook.
    (0x010618, 0x010684),  # Walk the constructor descriptor table.
    (0x0A7D48, 0x0A7E40),  # Initialize VSH stream objects.
    (0x0AE450, 0x0AE4B4),  # Initialize the descriptor bookkeeping table.
    (0x0AE5E8, 0x0AE6BC),  # Shell-local memset.
    (0x0AE958, 0x0AE9AC),  # Initialize stream locks.
    (0x0AE9AC, 0x0AE9E8),  # Initialize the stream library lock.
    (0x0BB0B8, 0x0BB154),  # VSH application entry.
    (0x0C94A4, 0x0C94C4),  # LV2 memory allocation wrapper.
    (0x0C94C4, 0x0C94E4),  # LV2 memory-container allocation wrapper.
    (0x0CA054, 0x0CA06C),  # Set the startup allocator attributes.
    (0x5FBE60, 0x5FBE9C),  # Initialize the shell arena once.
    (0x6022D4, 0x602410),  # Publish and initialize the shell arena.
    (0x602740, 0x6027A4),  # Shell arena defaults.
    (0x6027A4, 0x602800),  # Shell arena first free chunk.
    (0x602800, 0x602830),  # Shell arena bin links.
    (0x6029FC, 0x602A08),  # Resolve the shell arena lock.
    (0x602D38, 0x602D7C),  # Create the shell arena lock.
    (0x602D7C, 0x602E74),  # Initialize the shell arena header.
    (0x602E74, 0x602EEC),  # Initialize the shell arena allocator.
    (0x604D08, 0x604D94),  # Construct the shell arena over guest memory.
    (0x609030, 0x609174),  # Allocate the startup callback table.
    (0x609330, 0x609348),  # Install the first startup hook.
    (0x609348, 0x609360),  # Install the second startup hook.
    (0x60BE14, 0x60BF38),  # Register the initial process object.
    (0x60C710, 0x60C78C),  # Finish the first TLS slot and enter libc.
    (0x60CC34, 0x60CD7C),  # Additional libc synchronization objects.
    (0x60D078, 0x60D13C),  # Lightweight mutex initialization.
    (0x60D2A0, 0x60D32C),  # Uncontended lightweight mutex unlock.
    (0x60D7A0, 0x60D828),  # Uncontended lightweight mutex lock.
    (0x60D828, 0x60D8C0),  # Compute the startup timestamp.
    (0x60ED28, 0x60ED8C),  # Heap mutex creation.
    (0x60ED8C, 0x60EE44),  # One-time heap initialization.
    (0x60EE44, 0x60EEA8),  # Create an arena's lightweight mutex.
    (0x60EF14, 0x60EF48),  # Lock an arena.
    (0x60EF48, 0x60EF78),  # Unlock an arena.
    (0x60F0F4, 0x60F180),  # Free into an arena under its lock.
    (0x60F180, 0x60F230),  # Allocate from an arena under its lock.
    (0x60F448, 0x60F5C0),  # Create the process heap.
    (0x60F738, 0x60F79C),  # Initialize the first free chunk.
    (0x60F79C, 0x60F7CC),  # Initialize the arena bins.
    (0x60F838, 0x60F85C),  # Resolve an arena's lightweight mutex.
    (0x60FB44, 0x60FBF4),  # Initial allocator configuration.
    (0x60FBF4, 0x60FCEC),  # Allocate and initialize the arena header.
    (0x60FCEC, 0x60FD7C),  # Heap arena setup.
    (0x60FD7C, 0x61069C),  # Free a guest arena allocation.
    (0x61069C, 0x611880),  # Guest arena allocation.
    (0x611880, 0x6118F4),  # Name and publish the arena.
    (0x611A44, 0x6127C8),  # Guest memcpy.
    (0x613978, 0x613A90),  # Guest memset.
    (0x614DC4, 0x614E78),  # Guest bounded string copy.
    (0x615BA4, 0x615C5C),  # libc heap entry.
    (0x615C5C, 0x615C8C),  # Free from the default arena.
    (0x615CC4, 0x615CF8),  # Allocate from the default arena.
    (0x615D4C, 0x615D60),  # Read a nonzero guest timebase value.
    (0x634E48, 0x634EE4),  # Allocate the shell arena.
)


KNOWN_PRX = {
    "libfs_utility2.elf": ("libfs_utility2", "/dev_flash/sys/internal/libfs_utility2.sprx",
                           BOOT_UTILITY[1], BOOT_UTILITY_SHA256, 15000),
    "sys_audio.elf": ("sys_audio", "/dev_flash/sys/internal/sys_audio.sprx",
                      0x08900000, "5ba5d0a05c98b5a000933705d2edd8c3b3dc5fec38a88c1fe11f907986a1e653",
                      95000),
    "libsre.elf": ("libsre", "/dev_flash/sys/external/libsre.sprx",
                   0x08a00000, "9e7ee6edc99b1d372686cf927b883b18f19ed4d32d1faf35e214cca4ae0737b6",
                   60000),
    "libadec.elf": ("libadec", "/dev_flash/sys/external/libadec.sprx",
                    0x08b00000, "88a8f75b97f59930c88695e4436383300f2112badfa44ea4e6dccad6eda60f61",
                    20000),
    "libac3dec.elf": ("libac3dec", "/dev_flash/sys/external/libac3dec.sprx",
                      0x08c00000, "e6f24d86856b0b2ff50f4b8e904ec8810bc7ab18beb98c11457ccd07e516b2bd",
                      35000),
    "paf_ext.elf": ("paf_ext", "/dev_flash/vsh/module/paf_ext.sprx",
                    0x08d00000, "6201c866ba2876de20e353edb80da3392645f756ceb89c176bfa4bb03263be46",
                    200000),
    "qglbase.elf": ("qglbase", "/dev_flash/vsh/module/qglbase.sprx",
                    0x08e00000, "ae4dff29840c96e2e71e9662fff68fbec9cba1c64abfba6bdefcb1fcfe06a9ef",
                    140000),
    "vshmain_ext.elf": ("vshmain_ext", "/dev_flash/vsh/module/vshmain_ext.sprx",
                        0x08600000, "91c3a2c1f0bc069e136f3fbeca0a2da60ab4f52337cccd0534454269b6eca37d",
                        30000),
    "libfs_utility_init.elf": ("libfs_utility_init", "/dev_flash/sys/internal/libfs_utility_init.sprx",
                               0x08f00000, "6fdcb1ab4a25c29230dbd5fdf0f2594ee8c9c5187ee3c13dbd384128c2504b9a",
                               60000),
    "vshmain_util.elf": ("vshmain_util", "/dev_flash/vsh/module/vshmain_util.sprx",
                         0x08700000, "808eabb8181d74c13167577e522c859a804e6236d10a1298d772de76dbb06916",
                         15000),
    "xmb_plugin.elf": ("xmb_plugin", "/dev_flash/vsh/module/xmb_plugin.sprx",
                       0x08400000, "553b3e212cb4b343f98f20f52664a4ffd8993b75318a003d892284b18f0462c9",
                       55000),
    "mms.elf": ("mms", "/dev_flash/vsh/module/mms.sprx",
                0x09000000, "3b16fc41131fca40d058e790e517e8a43ca947f2ec5083d06afd54a7c4cb373f",
                260000),
    "custom_render_plugin.elf": ("custom_render_plugin", "/dev_flash/vsh/module/custom_render_plugin.sprx",
                                 0x09200000, "63cdee01a142bd4b4cf565da7a866513bc94e5f58e5bf2ece5b630007c3aa088",
                                 220000),
    "basic_plugins.elf": ("basic_plugins", "/dev_flash/vsh/module/basic_plugins.sprx",
                          0x09400000, "29a7fec140c26b1b574fff6e05459935ec25498709a8efc08d5cc5da9c83bc3c",
                          140000),
    "mms_db_full.elf": ("mms_db_full", "/dev_flash/vsh/module/mms_db_full.sprx",
                        0x09600000, "702389d386bf60598f5e72052afe1c28b90e8ce10695149a5d5d46426b963361",
                        40000),
    "mms_ext_full.elf": ("mms_ext_full", "/dev_flash/vsh/module/mms_ext_full.sprx",
                         0x09700000, "683aae5ecd57013af5ba68ae0db72c44f8ea7615d1d45f69a1924bddc5f9f9ef",
                         60000),
    "mms_schema.elf": ("mms_schema", "/dev_flash/vsh/module/mms_schema.sprx",
                       0x09800000, "ab833efdef5a06b437f918836b5524e9ff681bbe8a9020d1968689f483a8fefd",
                       40000),
    "libfs_utility_full.elf": ("libfs_utility_full", "/dev_flash/sys/internal/libfs_utility_full.sprx",
                               0x09900000, "f519759b800c07059bc563354253c33bdfebb2fdb8387f79cfcc3aa875fe67c3",
                               60000),
    "paf_web.elf": ("paf_web", "/dev_flash/vsh/module/paf_web.sprx",
                    0x09a00000, "72ec559ff8a1974f312d39d5630c7c8c13f61c0d72b3b0c39b0d1129b94508b3",
                    80000),
    "paf_psjs.elf": ("paf_psjs", "/dev_flash/vsh/module/paf_psjs.sprx",
                     0x09b00000, "37437f3a42353ccb44872a405d0cac6cf7cc040d7a18c3aa434fe885539074ac",
                     80000),
    "libjpgdec.elf": ("libjpgdec", "/dev_flash/sys/external/libjpgdec.sprx",
                      0x09c00000, "57130618073ca4f597e27f7975d0d99a0232a24958bc06ae76e91714804e9d6a",
                      80000),
    "libpngdec.elf": ("libpngdec", "/dev_flash/sys/external/libpngdec.sprx",
                      0x09d00000, "d6bced62e9c62f27d0654cb9f44dc68e1e9f680b31ca6ba2f5032544a8c662b9",
                      80000),
    "libgifdec.elf": ("libgifdec", "/dev_flash/sys/external/libgifdec.sprx",
                      0x09e00000, "9f2a6679374be561cf18c05f62cc2b6dfcd0c75e24ee8fd6adb5fadca97939ad",
                      40000),
    "libvdec.elf": ("libvdec", "/dev_flash/sys/external/libvdec.sprx",
                    0x09f00000, "cb9c45ce75a74e0e39d84ff16a45af8d08f01f4ab1407dca0df43f1066b93b42",
                    40000),
    "libdmux.elf": ("libdmux", "/dev_flash/sys/external/libdmux.sprx",
                    0x0a000000, "2a53cad71a50e2042a7f78ff61675e99deebbdb0be57ab6fdeeaf85b224ca918",
                    20000),
    "libdmuxpamf.elf": ("libdmuxpamf", "/dev_flash/sys/external/libdmuxpamf.sprx",
                        0x0a100000, "792e1fd566717b15a6f5a270cbcb3092ce84abc7f562632fcc1bc580b5960579",
                        30000),
    "libpamf.elf": ("libpamf", "/dev_flash/sys/external/libpamf.sprx",
                    0x0a200000, "363d9681d7f24201b1dfb9cc8714e7182a72a25a57734db2a7e1c3dccad09646",
                    20000),
    "libatxdec.elf": ("libatxdec", "/dev_flash/sys/external/libatxdec.sprx",
                      0x0a300000, "cad06f3a72111aca8f4d6a9c7397310a40a9ef98c703406a75935aaa422f1da1",
                      30000),
    "libat3dec.elf": ("libat3dec", "/dev_flash/sys/external/libat3dec.sprx",
                      0x0a400000, "67f51c3a556fef540ca5da15b1f7560d949640a7607fe4629c3c767264b6ad1b",
                      30000),
    "libavcdec.elf": ("libavcdec", "/dev_flash/sys/external/libavcdec.sprx",
                      0x0a500000, "3667a85df27de2da8c05980f4465a4c9a2f0e7c549edd5c316c339583688d23a",
                      40000),
    "libatrac3plus.elf": ("libatrac3plus", "/dev_flash/sys/external/libatrac3plus.sprx",
                          0x0a700000, "85b16a71db983ba298c881d4f439e0930969a1455d07fbebbe59ea4a3df04151",
                          20000),
    "libsmvd4.elf": ("libsmvd4", "/dev_flash/sys/external/libsmvd4.sprx",
                     0x0a800000, "ea645aeab23737affd3d410656151ab25e7f4a44cc9147ac4d6e294496a60a94",
                     40000),
    "libasfparser2.elf": ("libasfparser2", "/dev_flash/sys/internal/libasfparser2.sprx",
                          0x0a900000, "2aac176ee7edf89c9793611dc2c8cba9e187bbcb4ad0514097dd9a977e467273",
                          40000),
    "msmw1.elf": ("msmw1", "/dev_flash/vsh/module/msmw1.sprx",
                  0x0aa00000, "5124e012085e83d15f3b3a2f3c08fe11c918ca23003f28c407271df03816442f",
                  80000),
    "msmw2.elf": ("msmw2", "/dev_flash/vsh/module/msmw2.sprx",
                  0x0ab00000, "44cea7dd54da54895f6aa7a5065d9c699be3072f34b9d8e2278f0e995b30c3d4",
                  350000),
    "sacd.elf": ("sacd", "/dev_flash/vsh/module/sacd.sprx",
                 0x0ad00000, "86fceb231ade166b6b88f979f4c879d67c7fc97c2626486e7f9ce318944c2cda",
                 30000),
    "libmtp.elf": ("libmtp", "/dev_flash/vsh/module/libmtp.sprx",
                   0x0ae00000, "8c17672b719181545e40e5fe34a7827f98ffb6109b8c09379d3decf043de6407",
                   40000),
    "soundvisualizer_plugin.elf": ("soundvisualizer_plugin", "/dev_flash/vsh/module/soundvisualizer_plugin.sprx",
                                   0x0af00000, "05786d2313e39a38cb036d809eabc351933e3b8c562eedea61574b2ca48846e7",
                                   20000),
    "sysconf_plugin.elf": ("sysconf_plugin", "/dev_flash/vsh/module/sysconf_plugin.sprx",
                           0x0b000000, "89f2f34dd8aebdc951bd4506eba0b66f8284925d544f1825dc2c434fe266659b",
                           400000),
    "libtiffdec.elf": ("libtiffdec", "/dev_flash/sys/internal/libtiffdec.sprx",
                       0x0b300000, "85a777333f794d386133893201ec67edef6c879cd50db7fb44ae7e3377cc3891",
                       30000),
    "libjpgenc.elf": ("libjpgenc", "/dev_flash/sys/external/libjpgenc.sprx",
                      0x0b400000, "4f75dc36709670f2abc45de988c919ad40e9e03830d134450c8fa4946334441b",
                      60000),
    "libpngenc.elf": ("libpngenc", "/dev_flash/sys/external/libpngenc.sprx",
                      0x0b500000, "7819156f70ec58558a1842155917594bbbd0d0c13b79686677aa441e88881db7",
                      60000),
    "mms_maintenance.elf": ("mms_maintenance", "/dev_flash/vsh/module/mms_maintenance.sprx",
                            0x0b600000, "141074b5637542bf3b1c42a906b17df3f6bbb9f6162c86ea533fb25cd15b3323",
                            80000),
    "mms_ext_mini.elf": ("mms_ext_mini", "/dev_flash/vsh/module/mms_ext_mini.sprx",
                         0x0b700000, "e29b5edbcb8d3d6c6987fc480f4e0647ce13a90a117e039e11d00cd5529b2662",
                         30000),
    "libft2d.elf": ("libft2d", "/dev_flash/sys/internal/libft2d.sprx",
                    0x0b800000, "ea5d6fc028851e064c432218d0fb1472c99b8de7343e9209e9b88414dedd1702",
                    40000),
    "x3_amgsdk.elf": ("x3_amgsdk", "/dev_flash/vsh/module/x3_amgsdk.sprx",
                      0x0b900000, "f8ae1a7674798c52d9b89f767ed073c2ef4fe78abb08efc8160ca07c4c2ac1e7",
                      40000),
    "x3_mdimp1.elf": ("x3_mdimp1", "/dev_flash/vsh/module/x3_mdimp1.sprx",
                      0x0ba00000, "0bb0cec9f5c61b56ba93c892ba680ca3407a7a4e51092b5779fca59bd9ce4151",
                      40000),
    "x3_mdimp2.elf": ("x3_mdimp2", "/dev_flash/vsh/module/x3_mdimp2.sprx",
                      0x0bb00000, "23ab34265a60f58b33a3fb194b3913072b17d722bfc26fafd5a513ed38ec181a",
                      40000),
    "x3_mdimp3.elf": ("x3_mdimp3", "/dev_flash/vsh/module/x3_mdimp3.sprx",
                      0x0bc00000, "58bddd64e48795d723b639dce6854202d6ba9e6d4603dcdf5d4bac62f48554f9",
                      40000),
    "x3_mdimp4.elf": ("x3_mdimp4", "/dev_flash/vsh/module/x3_mdimp4.sprx",
                      0x0bd00000, "22a4db2b402016696ad35b8f95a89a0b20044dd1dc81e4506a655e26c7faf050",
                      40000),
    "x3_mdimp5.elf": ("x3_mdimp5", "/dev_flash/vsh/module/x3_mdimp5.sprx",
                      0x0be00000, "2ea1a0bf68f386e5cf949dcbf06666d6c97c7057a1deebf0967f2819683c11e8",
                      40000),
    "x3_mdimp6.elf": ("x3_mdimp6", "/dev_flash/vsh/module/x3_mdimp6.sprx",
                      0x0bf00000, "b76a00c096ebdfcad56d0bd9d6c45fff5f7771e85e7bff7c104dacc70cb23909",
                      60000),
    "x3_mdimp7.elf": ("x3_mdimp7", "/dev_flash/vsh/module/x3_mdimp7.sprx",
                      0x0c000000, "da3014ebbbf490ad0dcb9c054d47fe428daf312637c73759d2507f0d17a0635f",
                      40000),
    "x3_mdimp8.elf": ("x3_mdimp8", "/dev_flash/vsh/module/x3_mdimp8.sprx",
                      0x0c100000, "b46bd018f9ea936a13050bb71fd1adc6a62a3af592a713db21a6da63aa780298",
                      40000),
    "x3_mdimp9.elf": ("x3_mdimp9", "/dev_flash/vsh/module/x3_mdimp9.sprx",
                      0x0c200000, "9484532e5f5b02e7dae12d75428ba269d177a0f6be47d95f69db2c8cb357f70d",
                      40000),
    "x3_mdimp10.elf": ("x3_mdimp10", "/dev_flash/vsh/module/x3_mdimp10.sprx",
                       0x0c300000, "3dc35f4c2ac142aff7875ca5b09d957bebc03e72a6f26de010d300c6e73aaece",
                       100000),
    "x3_mdimp11.elf": ("x3_mdimp11", "/dev_flash/vsh/module/x3_mdimp11.sprx",
                       0x0c400000, "fdc1680c8eb99a5f1e6e781c7879eec6461a589bfe3bfd6331aa00e7a59890c6",
                       40000),
    "x3_mdimp12.elf": ("x3_mdimp12", "/dev_flash/vsh/module/x3_mdimp12.sprx",
                       0x0c500000, "a6f06be13c2806b960176b6dffc3325cc26bbc096c5e00d5f29cbf4fc3a96a73",
                       40000),
    "mms_cls.elf": ("mms_cls", "/dev_flash/vsh/module/mms_cls.sprx",
                    0x0c600000, "4bd9eb4751ed9f0691ea8a78a2f9cc52e8f6bc38e0da7d2dca687adbd68dc376",
                    120000),
    "libmcadpt.elf": ("libmcadpt", "/dev_flash/sys/internal/libmcadpt.sprx",
                      0x0c700000, "86a4684bef04b0bb996a8f17706244d7f78ad5a8a98c7acfc40aba13ceaa469f",
                      20000),
    "vmclib.elf": ("vmclib", "/dev_flash/vsh/module/vmclib.sprx",
                   0x0c800000, "44c19be701cf43644d1eb6bf4eafcb37deb2b5fa911550ae2dc1c0e3a541f1b5",
                   40000),
    "np_trophy_util.elf": ("np_trophy_util", "/dev_flash/vsh/module/np_trophy_util.sprx",
                           0x0c900000, "7eef5982026ac3d40dacc11473663a8da7e61c0f3efd4e733163928c5d8b3c22",
                           120000),
    "mintx_client.elf": ("mintx_client", "/dev_flash/vsh/module/mintx_client.sprx",
                         0x0ca00000, "74f921fc0d76b47bb42f180ad8bf3f2155017bbbbbfb3e96d867b9a1e79ab754",
                         140000),
    "mintx_client_upload.elf": ("mintx_client_upload", "/dev_flash/vsh/module/mintx_client_upload.sprx",
                                0x0cb00000, "d12cb604b8ff3b6185b5ef2f5a70b26af682493b34be3d5a547e58d9c4dcf5d6",
                                60000),
    "explore_plugin.elf": ("explore_plugin", "/dev_flash/vsh/module/explore_plugin.sprx",
                           0x08000000, "80b08ea439bf4fdb18999facd058cb468576ef8437bd9141332300836755c5b9", 700000),
    "raf.elf": ("raf", "/dev_flash/vsh/module/raf.sprx",
                0x0cc00000, "bf2e7a56b5080c96de4d5f4728ee92495b2ed66c7346970ec672bc63fa47820f",
                120000),
    "user_plugin.elf": ("user_plugin", "/dev_flash/vsh/module/user_plugin.sprx",
                        0x0cd00000, "4b48086316296a7590271edb5d3555b45d74a1c0b2e7063b8a9bd80b9a622eb5",
                        15000),
    "idle_plugin.elf": ("idle_plugin", "/dev_flash/vsh/module/idle_plugin.sprx",
                        0x0cd80000, "55d002794bf2a67468a6d57b976fe705b08374bc88f0ea2987e8200488b61359",
                        10000),
    "explore_category_user.elf": ("explore_category_user", "/dev_flash/vsh/module/explore_category_user.sprx",
                                  0x0ce00000, "667b67f65a6173754fb4773e3df2709c8c53c0624281a789c371c33257160870",
                                  160000),
    "explore_category_sysconf.elf": ("explore_category_sysconf", "/dev_flash/vsh/module/explore_category_sysconf.sprx",
                                     0x0cf00000, "fab32ab860597b66d42c9d4a8e2048731319e2001cacfdf6a86162ab6608179a",
                                     130000),
    "explore_category_game.elf": ("explore_category_game", "/dev_flash/vsh/module/explore_category_game.sprx",
                                  0x0d000000, "fb552ffee0fab79490030359987cf0ea4d0f63a78e2c7b8d905c627d5034c6b0",
                                  250000),
    "explore_category_photo.elf": ("explore_category_photo", "/dev_flash/vsh/module/explore_category_photo.sprx",
                                   0x0d200000, "8064524783b525f305c670f04d6f0ea1fa22de0a4577f6a74119ef0fa4485029",
                                   240000),
    "explore_category_music.elf": ("explore_category_music", "/dev_flash/vsh/module/explore_category_music.sprx",
                                   0x0d400000, "ba2abeb28ef5838a23ff109218a029b1dbc5b095cbed92521610e8d538542574",
                                   260000),
    "explore_category_video.elf": ("explore_category_video", "/dev_flash/vsh/module/explore_category_video.sprx",
                                   0x0d600000, "6966e071e0460a30825866bd56ae5055b4a0e986a0270c2351c9f77d83809ce0",
                                   280000),
    "explore_category_tv.elf": ("explore_category_tv", "/dev_flash/vsh/module/explore_category_tv.sprx",
                                0x0d800000, "d72290e387374aea98e886dd4fcd417f0b4c73f3bf8f73fa6ecd73f88af3aee9",
                                220000),
    "explore_category_network.elf": ("explore_category_network", "/dev_flash/vsh/module/explore_category_network.sprx",
                                     0x0da00000, "45e6d902029fb96b4997a2b0281b3a006f59559ebc710fb48724806f07b09318",
                                     220000),
    "explore_category_psn.elf": ("explore_category_psn", "/dev_flash/vsh/module/explore_category_psn.sprx",
                                 0x0dc00000, "2984b20181758ebf38935a182cbc81f7c9fc0be4d8cacb2665856d23f2bd4f3c",
                                 240000),
    "explore_category_friend.elf": ("explore_category_friend", "/dev_flash/vsh/module/explore_category_friend.sprx",
                                    0x0de00000, "afa2493fd9f99e646b4730af1610fa89f826c716fbd065bcaa80643cd46b55a5",
                                    240000),
    "eseidle.elf": ("eseidle", "/dev_flash/vsh/module/eseidle.sprx",
                    0x0e000000, "85b5b9f1f5f8ca305922c54d134c9ef57c4a91c8f1f4da27a350ed1b64867bef",
                    10000),
    "eseibrd.elf": ("eseibrd", "/dev_flash/vsh/module/eseibrd.sprx",
                    0x0e010000, "d529c2ccb2e07393f6dc12999bd0687effaf1df30a94d81cbd7a2f9954bd5ede",
                    10000),
    "eselock.elf": ("eselock", "/dev_flash/vsh/module/eselock.sprx",
                    0x0e020000, "c5dd5f8dcfb5531b9cdda2a35a3a15f853abc0d3454f9ed890b080c7452b375f",
                    10000),
    "esehttp.elf": ("esehttp", "/dev_flash/vsh/module/esehttp.sprx",
                    0x0e040000, "b94448af23bcd81f5bf519cf3a47474a0cb6dfdb57b844f7a9c60f9fa60cd928",
                    30000),
    "category_setting_plugin.elf": ("category_setting_plugin", "/dev_flash/vsh/module/category_setting_plugin.sprx",
                                    0x0e080000, "34795cd610b89f2fb48d2e40358d7dcb528b49ee0b09b55ff7f103535c1604eb",
                                    25000),
    "netconf_plugin.elf": ("netconf_plugin", "/dev_flash/vsh/module/netconf_plugin.sprx",
                          0x0e100000, "73b77b1a7e71b66c4a44aac251eabf5fa1c8c7e3818dc4c0446a64ad0abf5034",
                          60000),
    "osk_plugin.elf": ("osk_plugin", "/dev_flash/vsh/module/osk_plugin.sprx",
                      0x0e140000, "7f25541992250b828eba3c729c02833ecf5daa72260f66e14e52fc0e00a8803e",
                      40000),
    "oskpanel_plugin.elf": ("oskpanel_plugin", "/dev_flash/vsh/module/oskpanel_plugin.sprx",
                           0x0e170000, "6b7fa448bf991921cc105d1a9f3d200940737f88de1a1c6e581ceb4235d17144",
                           70000),
    "oskfullkeypanel_plugin.elf": ("oskfullkeypanel_plugin", "/dev_flash/vsh/module/oskfullkeypanel_plugin.sprx",
                                  0x0e1b0000, "7b33ffb59d8cee5893dbc4dab784dfeed7d3e7b045a4f5b7f3f315d2d2b64256",
                                  70000),
    "ime.elf": ("ime", "/dev_flash/vsh/module/ime.sprx",
               0x0e200000, "1e5420a447943bbf0213eb8253a71d87e3afa9eefc9cd4f99653a4190825322c",
               80000),
    "ime_zi.elf": ("ime_zi", "/dev_flash/vsh/module/ime_zi.sprx",
                  0x0e250000, "f569de837200946b7b359309a6432961210c7ac4d8234a41fdce6d84fbb54e56",
                  50000),
    "deviceconf_plugin.elf": ("deviceconf_plugin", "/dev_flash/vsh/module/deviceconf_plugin.sprx",
                             0x0e290000, "74e5b11cf9589677b9bd92481935cd9fea826cf676dc20680da8876770226573",
                             60000),
    "profile_plugin.elf": ("profile_plugin", "/dev_flash/vsh/module/profile_plugin.sprx",
                          0x0e310000, "60d785935b22d45b183865668088b4689932c34163a86379784eb3e035bccb8d",
                          100000),
    "poweroff_plugin.elf": ("poweroff_plugin", "/dev_flash/vsh/module/poweroff_plugin.sprx",
                           0x0e380000, "50d37d1230fca97f8fea7fce3bf8dd7ad85ef52d4404e39c80704afe28529f5f",
                           20000),
    "gamedata_plugin.elf": ("gamedata_plugin", "/dev_flash/vsh/module/gamedata_plugin.sprx",
                           0x0e3a0000, "f7faf3673f703f6f109537e172461c726b812db24a7b6c89b30ce532212fd87f",
                           10000),
    "qgl_canyon_app.elf": ("qgl_canyon_app", "/dev_flash/vsh/module/qgl_canyon_app.sprx",
                          0x0e3b0000, "884d5401906297be99faad3e0f20778779b9c467f06071dc61a9ea9fc86920e3",
                          50000),
    # The plugins below open from the XMB's menus. They fill the space that the modules above leave.
    "videoplayer_plugin.elf": ("videoplayer_plugin", "/dev_flash/vsh/module/videoplayer_plugin.sprx",
        0x0e3e0000, "b52758709eadefdc61abf446e281e6602c09b26446ff7be9bd0c6d55164ed563",
        840000),
    "videoplayer_util.elf": ("videoplayer_util", "/dev_flash/vsh/module/videoplayer_util.sprx",
        0x0ea40000, "0e4ed601fe8a930fd868470948c3aadb3616eb1f17d50fb0125173bdd29adc65",
        730000),
    "post_nr.elf": ("post_nr", "/dev_flash/vsh/module/post_nr.sprx",
        0x0f020000, "4160ca726a5323ef3309d3119ef2aef11df2923970f4b23e7ec101ab7939756f",
        30000),
    "photoviewer_plugin.elf": ("photoviewer_plugin", "/dev_flash/vsh/module/photoviewer_plugin.sprx",
        0x0f330000, "755a2bf615330bcccee8bd62ef12e56240ebdceccddd4c5a90c6933c3d93c54f",
        450000),
    "audioplayer_plugin_dummy.elf": ("audioplayer_plugin_dummy", "/dev_flash/vsh/module/audioplayer_plugin_dummy.sprx",
        0x09460000, "5fb5d170678ed259ea7527090e8e396ee4eb7dd06c925fd7bde70111cf4b71d5",
        10000),
    "sacd_plugin.elf": ("sacd_plugin", "/dev_flash/vsh/module/sacd_plugin.sprx",
        0x0d100000, "c00c6af0142d0d672a4df02e3f7e95b75db2e21bd5d97cff71049367fea6afa2",
        220000),
    "mtpinitiator_plugin.elf": ("mtpinitiator_plugin", "/dev_flash/vsh/module/mtpinitiator_plugin.sprx",
        0x08d50000, "74d4e2570617c81007183b19fc3b1d37e381b1e788d2a06a9eddc0f97d05909f",
        160000),
    "ps3_savedata_plugin.elf": ("ps3_savedata_plugin", "/dev_flash/vsh/module/ps3_savedata_plugin.sprx",
        0x08e80000, "cda771f212172cd788a3034518af3760470006fe4f50b15b836b80c921605e64",
        130000),
    "libm4aacdec.elf": ("libm4aacdec", "/dev_flash/sys/external/libm4aacdec.sprx",
        0x0b380000, "d99cb2fa23779718a1c272df2189afc0447bbf6935d6c1320040eaf3d14fa00c",
        110000),
    "audioplayer_plugin.elf": ("audioplayer_plugin", "/dev_flash/vsh/module/audioplayer_plugin.sprx",
        0x0ac90000, "f873a52e9d7a2de8444bb4afde7c5254dfcd2fa101752ef07a4aeb73552c3825",
        110000),
    "download_plugin.elf": ("download_plugin", "/dev_flash/vsh/module/download_plugin.sprx",
        0x0cd10000, "7d779f267e970e586d0e141b1418c40a572be23f52d4f43751529bf9743cac6c",
        90000),
    "friendim_plugin.elf": ("friendim_plugin", "/dev_flash/vsh/module/friendim_plugin.sprx",
        0x0cd90000, "756863302b110ca7cb0e0c169168524c1cd1c102e317cac2a447208c88f518c1",
        110000),
    "friendtrophy_plugin.elf": ("friendtrophy_plugin", "/dev_flash/vsh/module/friendtrophy_plugin.sprx",
        0x0e090000, "9ac1dea10b391f9bb7a58fc934a361216632e5839be945f536b916d67fc2953b",
        110000),
    "nas_plugin.elf": ("nas_plugin", "/dev_flash/vsh/module/nas_plugin.sprx",
        0x0cf80000, "7b553d7de44efcb3423bc2ea1255d9823a1d6a496ca7cd50a8a193abfbd8a053",
        100000),
    "libm4aacdec2ch.elf": ("libm4aacdec2ch", "/dev_flash/sys/external/libm4aacdec2ch.sprx",
        0x0c670000, "4c48f95ac68b4b1c778fb1f6e32b98df8e4bcbeee38d361dcb5f982a4c89f13b",
        110000),
    "bdp_plugin.elf": ("bdp_plugin", "/dev_flash/vsh/module/bdp_plugin.sprx",
        0x0a720000, "9d4077e03374601b87bc61ead1936aacd994823f0700d6df2ba7b8d8b1ea2400",
        90000),
    "game_ext_plugin.elf": ("game_ext_plugin", "/dev_flash/vsh/module/game_ext_plugin.sprx",
        0x0bfa0000, "93bc7534a203f496d29ba2b2bef7f5eeb93974f8d333586a5c20c490a4aeb89d",
        80000),
    "libvideoSubsystem.elf": ("libvideoSubsystem", "/dev_flash/vsh/module/libvideoSubsystem.sprx",
        0x0cea0000, "c9069115cc821dea0750f48268a831adba4111f0c39bda6a41f5b8ac789a48d6",
        90000),
    "newstore_effect.elf": ("newstore_effect", "/dev_flash/vsh/module/newstore_effect.sprx",
        0x0ca70000, "6bf22fd97962a147700ed06f09da2f5d7e6122047499e8da3eb4a6574ec44d25",
        80000),
    "np_trophy_plugin.elf": ("np_trophy_plugin", "/dev_flash/vsh/module/np_trophy_plugin.sprx",
        0x0cc70000, "aa39ca10fa19dd2dbedc29f0391bbcbd6187bb1ad3528393b94596c566caadde",
        90000),
    "software_update_plugin.elf": ("software_update_plugin", "/dev_flash/vsh/module/software_update_plugin.sprx",
        0x08f60000, "978f05d3ebc832823ca1f6313be30c3897559dab955d51501100decc17fe9da9",
        90000),
    "vmc_savedata_plugin.elf": ("vmc_savedata_plugin", "/dev_flash/vsh/module/vmc_savedata_plugin.sprx",
        0x0aa60000, "6756f8e85861b4c15c053b41cd2fd15fef7e0cdeeabc564e9cc84d4235d50d6e",
        80000),
    "audioplayer_plugin_mini.elf": ("audioplayer_plugin_mini", "/dev_flash/vsh/module/audioplayer_plugin_mini.sprx",
        0x0c3b0000, "daba46479cba6700a47843b26dc463ed0edb8f54e7be0eafd9cab1c6d91ab0ce",
        70000),
    "photoupload_plugin.elf": ("photoupload_plugin", "/dev_flash/vsh/module/photoupload_plugin.sprx",
        0x0c960000, "570337d78dbc4801e7ed717f79e6746a866ca30db975d5cb29ee0fcba021a64a",
        80000),
    "remotedownload_plugin.elf": ("remotedownload_plugin", "/dev_flash/vsh/module/remotedownload_plugin.sprx",
        0x0c9b0000, "5acad70fcd429a292858b317d8b5c10da77011dc5f00aa026ccc55ece81d96d0",
        60000),
    "eula_net_plugin.elf": ("eula_net_plugin", "/dev_flash/vsh/module/eula_net_plugin.sprx",
        0x08fc0000, "7094439449f5ce47778dd453ef56b924b1f9761b67baf71d04833ac82e1088a0",
        60000),
    "ime_atok.elf": ("ime_atok", "/dev_flash/vsh/module/ime_atok.sprx",
        0x0aac0000, "e0f03f9734c5de0b67291fcacb1867d960cfe4461dec0f5fd2fca5623a10a872",
        70000),
    "print_plugin.elf": ("print_plugin", "/dev_flash/vsh/module/print_plugin.sprx",
        0x09c50000, "c1c62a4c5648fa142bbf6bc60adad3ca3a8db625650b9ab6d3c587d8b6fb2957",
        60000),
    "simple_music2_decode_plugin.elf": ("simple_music2_decode_plugin", "/dev_flash/vsh/module/simple_music2_decode_plugin.sprx",
        0x09c90000, "c9f3cf79a39fddc439089b166c0ebf4c8476f8aec86b1123d81a2555fa3a3a93",
        60000),
    "strviewer_plugin.elf": ("strviewer_plugin", "/dev_flash/vsh/module/strviewer_plugin.sprx",
        0x09d50000, "7d123d7a8fe2a07b4ce324a22297f87a0134e39e77648dea1328b69074778e09",
        20000),
    "autoupdateconf_plugin.elf": ("autoupdateconf_plugin", "/dev_flash/vsh/module/autoupdateconf_plugin.sprx",
        0x09cd0000, "b89cb1b6fac9e5fe5253b58cc4cdbff0e3da2ed92fca2908360252663bba1e59",
        40000),
    "filecopy_plugin.elf": ("filecopy_plugin", "/dev_flash/vsh/module/filecopy_plugin.sprx",
        0x0cad0000, "9050e5bbc358ce879ed33667b5a8f283e8b6f51522e74d9d230e5378941b9727",
        40000),
    "np_sns_plugin.elf": ("np_sns_plugin", "/dev_flash/vsh/module/np_sns_plugin.sprx",
        0x0ccd0000, "92e73ae9cb8145be4cf51598a1aa322835ac4fe4d804bdd4a91b4f3714254484",
        40000),
    "premo_plugin.elf": ("premo_plugin", "/dev_flash/vsh/module/premo_plugin.sprx",
        0x09d90000, "1f5cbc3cb059dc5573d41b8f9c338acfd121f6bda68cb1852b67c6fbe771ffbb",
        50000),
    "libmp3dec.elf": ("libmp3dec", "/dev_flash/sys/external/libmp3dec.sprx",
        0x09dc0000, "2653e03f17fd3013f7feb6e457519c9df6d5f1e82f9d56fe2083c96f92eedb6b",
        40000),
    "campaign_plugin.elf": ("campaign_plugin", "/dev_flash/vsh/module/campaign_plugin.sprx",
        0x0c720000, "db0ad6cba441c1f6027543c7982d9ff9ccee01b2783838a6aa7b467cd795e99a",
        30000),
    "dtcpip_util.elf": ("dtcpip_util", "/dev_flash/vsh/module/dtcpip_util.sprx",
        0x0e060000, "14081c0cd4fcf924791fb500fa33e08ab6e40a9026800e661eb0353f1420d3ef",
        30000),
    "friendml_plugin.elf": ("friendml_plugin", "/dev_flash/vsh/module/friendml_plugin.sprx",
        0x0af50000, "a9348d0495b7fb43a1119e06466aa987ba6cee36652b3ae4fae702f400016589",
        30000),
    "mms_minimdimp_mpeg.elf": ("mms_minimdimp_mpeg", "/dev_flash/vsh/module/mms_minimdimp_mpeg.sprx",
        0x0af70000, "7a4a285c1b8052191611fb4311f06b1d6f5d1435944efec7163d64e8af6d7dab",
        30000),
    "msmw3_senvuabs_only.elf": ("msmw3_senvuabs_only", "/dev_flash/vsh/module/msmw3_senvuabs_only.sprx",
        0x0afd0000, "ca34b8d8ea713f4763a9a3c14c2837b96bcddf32b3f6de0bb5e5a6892f813a66",
        20000),
    "np_eula_plugin.elf": ("np_eula_plugin", "/dev_flash/vsh/module/np_eula_plugin.sprx",
        0x08a40000, "1c933992d7f290f729cb8def6c1fabfa5f5f697470d3fe8d6d28f65907120f1b",
        30000),
    "np_oauth.elf": ("np_oauth", "/dev_flash/vsh/module/np_oauth.sprx",
        0x08a60000, "ca20f5ca0379aade9f0badfb69aff23a841e5234de9ffdb95a431d3cd0695084",
        20000),
    "npsignin_plugin.elf": ("npsignin_plugin", "/dev_flash/vsh/module/npsignin_plugin.sprx",
        0x08a80000, "272fc2df19d0bbf5c2e64af4d674594b9dcc3f9d51809ca43effeb44ace993f9",
        30000),
    "photo_network_sharing_plugin.elf": ("photo_network_sharing_plugin", "/dev_flash/vsh/module/photo_network_sharing_plugin.sprx",
        0x08aa0000, "2721ddb68f0fd1b3b8b048f5834df04a4c756bddf5bbd67ed90482dc2df55e80",
        30000),
    "playlist_plugin.elf": ("playlist_plugin", "/dev_flash/vsh/module/playlist_plugin.sprx",
        0x08ac0000, "49d21d3a4ea43dd1250bcad4f55e7d2ed1ad25089a375ec5b9bf58e042cac3be",
        30000),
    "scenefolder_plugin.elf": ("scenefolder_plugin", "/dev_flash/vsh/module/scenefolder_plugin.sprx",
        0x08ae0000, "652eddba34403b329396da12eb994656da7c61cb580bc7002831b3686af08de4",
        30000),
    "wboard_plugin.elf": ("wboard_plugin", "/dev_flash/vsh/module/wboard_plugin.sprx",
        0x0a840000, "f40c791d1efee2d37fd559dd4b319b0d09df975fff73258957d0b59ed56b2b03",
        30000),
    "libwmadec.elf": ("libwmadec", "/dev_flash/sys/external/libwmadec.sprx",
        0x0a860000, "f2a95e41446c6a8d00184393d05fa0b4800954530163127b8aa35a925c5e117c",
        40000),
    "ap_plugin.elf": ("ap_plugin", "/dev_flash/vsh/module/ap_plugin.sprx",
        0x089f0000, "6e11f7464224ccfb590698017799b6b2c1d3549b4120cec7979aec7742e80fe6",
        10000),
    "auth_plugin.elf": ("auth_plugin", "/dev_flash/vsh/module/auth_plugin.sprx",
        0x095f0000, "963606608c25cb63c5f2669a3d1402f2e763f4cfbe00a770d983946914415fdc",
        20000),
    "bdp_disccheck_plugin.elf": ("bdp_disccheck_plugin", "/dev_flash/vsh/module/bdp_disccheck_plugin.sprx",
        0x09df0000, "6fbbae05254a1f0bf47a5d22f625cc688333cad0cced5eba9eb49df22c87ac97",
        10000),
    "bdp_storage_plugin.elf": ("bdp_storage_plugin", "/dev_flash/vsh/module/bdp_storage_plugin.sprx",
        0x0aff0000, "35b5d16f9e0dfe49f0cfdd94cce53d6d0a401c777759954e5a75eb979891985d",
        10000),
    "closedcaption_config_plugin.elf": ("closedcaption_config_plugin", "/dev_flash/vsh/module/closedcaption_config_plugin.sprx",
        0x0cff0000, "640fcca284f76c66b58cf12b60cb6ea0b63f029df5b7ec112835ef9d52eabdf4",
        20000),
    "comboplay_plugin.elf": ("comboplay_plugin", "/dev_flash/vsh/module/comboplay_plugin.sprx",
        0x0e030000, "f2e0f60069308c6afd32f0ae7ef6b121eff90791c2a216ad88bb1f52e4809ac5",
        10000),
    "data_copy_plugin.elf": ("data_copy_plugin", "/dev_flash/vsh/module/data_copy_plugin.sprx",
        0x0a880000, "c345a23757640ee89fd3b4c5da93fa38efd0b059cfc88256f7d58591098a482c",
        20000),
    "divxdrm.elf": ("divxdrm", "/dev_flash/vsh/module/divxdrm.sprx",
        0x0a890000, "9f80930bdf0ae6323c7f65348b421effe6045f0b7aaa875fbe291b30f59a503a",
        10000),
    "dlna_plugin.elf": ("dlna_plugin", "/dev_flash/vsh/module/dlna_plugin.sprx",
        0x0a8a0000, "1a37a9570f0512ec4351d621394e22a17e35bc3e7aa0abad8120833df981fb88",
        20000),
    "eula_cddb_plugin.elf": ("eula_cddb_plugin", "/dev_flash/vsh/module/eula_cddb_plugin.sprx",
        0x0a8b0000, "f097af3a26947780221a212e299029918121572253cc723372c9aefb9146edde",
        20000),
    "eula_hcopy_plugin.elf": ("eula_hcopy_plugin", "/dev_flash/vsh/module/eula_hcopy_plugin.sprx",
        0x0a8c0000, "6dfe42689cccf17af9b49c84609a795378612bee3bd2a49880fc72172f48c6dc",
        20000),
    "gamelib_plugin.elf": ("gamelib_plugin", "/dev_flash/vsh/module/gamelib_plugin.sprx",
        0x0a8d0000, "75792829bbdb98fa52bab75ad5f9a88ec6889d9943cbe46c46e7153ab236da8b",
        10000),
    "gameupdate_plugin.elf": ("gameupdate_plugin", "/dev_flash/vsh/module/gameupdate_plugin.sprx",
        0x0a8e0000, "e5a82a640f9bc25ff55489659bbe8da0d1a7d218e3643f7d6be5271e9c850547",
        10000),
    "kensaku_plugin.elf": ("kensaku_plugin", "/dev_flash/vsh/module/kensaku_plugin.sprx",
        0x0a8f0000, "c8a17b229f9161776566350594d5ae060eeab585f9d9635619d7117b5f707768",
        10000),
    "libps2hdd.elf": ("libps2hdd", "/dev_flash/vsh/module/libps2hdd.sprx",
        0x0b440000, "8ca482034188b9324e67212521c28f4de37b8166069428a888cdc9dd27643c41",
        10000),
    "micon_lock_plugin.elf": ("micon_lock_plugin", "/dev_flash/vsh/module/micon_lock_plugin.sprx",
        0x0b450000, "1b40b2198cbdc75a87468a3fd2bd62c70aad082db13be398662ab4d11dcbdcc3",
        10000),
    "mms_minimdimp_avi.elf": ("mms_minimdimp_avi", "/dev_flash/vsh/module/mms_minimdimp_avi.sprx",
        0x0b460000, "1a7183a230dc564f43615e96e47c09747e7393659e71189d18aebd0dd505d0b6",
        10000),
    "mms_minimdimp_bmp.elf": ("mms_minimdimp_bmp", "/dev_flash/vsh/module/mms_minimdimp_bmp.sprx",
        0x0b470000, "3e8cdfcc0bb1cdacba211517fe5c10443f5183d977a3229ecd0439ba05692b09",
        10000),
    "mms_minimdimp_dir_gamehdd.elf": ("mms_minimdimp_dir_gamehdd", "/dev_flash/vsh/module/mms_minimdimp_dir_gamehdd.sprx",
        0x0b480000, "9ce1f1d8d5d4ab1d989aa0a024d36b51c29d195c720e95dd715616c147bafde5",
        10000),
    "mms_minimdimp_dir_npachive.elf": ("mms_minimdimp_dir_npachive", "/dev_flash/vsh/module/mms_minimdimp_dir_npachive.sprx",
        0x0b490000, "1a096b4b82db59a2474f20666de972e101e4c2186b197f8915a5647d10ca4ee2",
        10000),
    "mms_minimdimp_dir_ps3savedata.elf": ("mms_minimdimp_dir_ps3savedata", "/dev_flash/vsh/module/mms_minimdimp_dir_ps3savedata.sprx",
        0x0b4a0000, "afb06dd0fde89ba0d7310846b666826e8d2e3b526f812b9d257aaa2616ed0790",
        10000),
    "mms_minimdimp_gif.elf": ("mms_minimdimp_gif", "/dev_flash/vsh/module/mms_minimdimp_gif.sprx",
        0x0b4b0000, "d4085130e7cf0925087a12bf164f0fd87431ec3c11ae744da7f156b7ddcdd622",
        10000),
    "mms_minimdimp_jpeg.elf": ("mms_minimdimp_jpeg", "/dev_flash/vsh/module/mms_minimdimp_jpeg.sprx",
        0x0b4c0000, "f7a9a40ede257d7a6a9f8bff9ed202286e24bf6f8074c2c003769db806ebf5d7",
        10000),
    "mms_minimdimp_media_bdvd.elf": ("mms_minimdimp_media_bdvd", "/dev_flash/vsh/module/mms_minimdimp_media_bdvd.sprx",
        0x0b4d0000, "2e8e86d0c9fe8274b8d840eddf2e0963a8dfcfd4aabe1f5db5ea1c12165a474e",
        20000),
    "mms_minimdimp_media_cdda.elf": ("mms_minimdimp_media_cdda", "/dev_flash/vsh/module/mms_minimdimp_media_cdda.sprx",
        0x0b4e0000, "be02d649f727819f5e8e79924eb5eaacf395454370de9da6fcc7b9cc8a24c63d",
        10000),
    "mms_minimdimp_media_cdrom.elf": ("mms_minimdimp_media_cdrom", "/dev_flash/vsh/module/mms_minimdimp_media_cdrom.sprx",
        0x0b4f0000, "5a72df681e6fcf7bafefd0de05a44c5f1b3e2c4ec8d78b9e44d8d753922c4ddc",
        10000),
    "mms_minimdimp_media_gamedisc.elf": ("mms_minimdimp_media_gamedisc", "/dev_flash/vsh/module/mms_minimdimp_media_gamedisc.sprx",
        0x0b540000, "22b37ba9558d1ecf774e7bb936919028e4dfbe897fa4f0407a4bb36a58c6ceeb",
        20000),
    "mms_minimdimp_media_hdd.elf": ("mms_minimdimp_media_hdd", "/dev_flash/vsh/module/mms_minimdimp_media_hdd.sprx",
        0x0b550000, "7c7fdaf9da31a93cbeae720d537f53d71849a2f4ac47aa0db0ea90d7773f8438",
        10000),
    "mms_minimdimp_media_sacd.elf": ("mms_minimdimp_media_sacd", "/dev_flash/vsh/module/mms_minimdimp_media_sacd.sprx",
        0x0b560000, "f49c707c373e62dae2eb25e505ccbf908443685789428e587953baf2ecfdbfbe",
        10000),
    "mms_minimdimp_media_usbmass.elf": ("mms_minimdimp_media_usbmass", "/dev_flash/vsh/module/mms_minimdimp_media_usbmass.sprx",
        0x0b570000, "0eb4eb545da7bae2b4d3fea6924eb5ab3eb0061109ef9e8aaea9e52ca9fe819b",
        10000),
    "mms_minimdimp_mp3.elf": ("mms_minimdimp_mp3", "/dev_flash/vsh/module/mms_minimdimp_mp3.sprx",
        0x0b580000, "18528b196e9e2cc2571c61d7274b70767cdb07bfafcae636cf6d52518466db9a",
        10000),
    "mms_minimdimp_mp4aac.elf": ("mms_minimdimp_mp4aac", "/dev_flash/vsh/module/mms_minimdimp_mp4aac.sprx",
        0x0b590000, "993bf71a4f9c06dc11df1c792f9b6803b2fa73e25a6d072b80b2ea66393dc05d",
        20000),
    "mms_minimdimp_mp4video.elf": ("mms_minimdimp_mp4video", "/dev_flash/vsh/module/mms_minimdimp_mp4video.sprx",
        0x0b5a0000, "dee5f1a25e4446dfa4766c65f236898307772780868c7c475ce66db2adf05e5b",
        20000),
    "mms_minimdimp_mpo.elf": ("mms_minimdimp_mpo", "/dev_flash/vsh/module/mms_minimdimp_mpo.sprx",
        0x0b5b0000, "c285b1411c10a5181ec8a7d2fbb7bb432e02c945bbb0442dddc0a329eb0683fc",
        20000),
    "mms_minimdimp_msv.elf": ("mms_minimdimp_msv", "/dev_flash/vsh/module/mms_minimdimp_msv.sprx",
        0x0b5c0000, "dd0ed35a92d50410ecc574ee83450224d534b4c5802fb04f2735697e4ddc80ed",
        10000),
    "mms_minimdimp_music_default.elf": ("mms_minimdimp_music_default", "/dev_flash/vsh/module/mms_minimdimp_music_default.sprx",
        0x0b5d0000, "c6fad35c088d42f39ce52d74a7379e42c95704b39aaa9d9a3c9f4dc01cc79412",
        10000),
    "mms_minimdimp_photo_default.elf": ("mms_minimdimp_photo_default", "/dev_flash/vsh/module/mms_minimdimp_photo_default.sprx",
        0x0b5e0000, "9bd3c5c444d9ceed38c7c08190d52453562fa4040f812f98737aac7fc483e1bd",
        10000),
    "mms_minimdimp_png.elf": ("mms_minimdimp_png", "/dev_flash/vsh/module/mms_minimdimp_png.sprx",
        0x0b5f0000, "dd7abc5d0ec14ba05bb3211e7d2b982c8de2521989364264419ba10cd5bef265",
        10000),
    "mms_minimdimp_riff.elf": ("mms_minimdimp_riff", "/dev_flash/vsh/module/mms_minimdimp_riff.sprx",
        0x0b640000, "6690a846e88f165e35cf22f9aeae41d5975b99f83827080084966ab2eeae2b65",
        10000),
    "mms_minimdimp_tiff.elf": ("mms_minimdimp_tiff", "/dev_flash/vsh/module/mms_minimdimp_tiff.sprx",
        0x0b650000, "8cf9554eaa432db60545094ad497b6d8b7b76d84b14801053c3231ad97515d76",
        10000),
    "mms_minimdimp_video_default.elf": ("mms_minimdimp_video_default", "/dev_flash/vsh/module/mms_minimdimp_video_default.sprx",
        0x0b660000, "04398e01c1b6c16e9d1a8327e6f4b529ad82dbacc14a6806d1c1c8ed067aa6cd",
        10000),
    "musicbrowser_plugin.elf": ("musicbrowser_plugin", "/dev_flash/vsh/module/musicbrowser_plugin.sprx",
        0x0b670000, "a4f22b0a869767f2c9a9655d6cd17a7f042c4da88910134e4f716fb559bfc8e1",
        20000),
    "np_matching_plugin.elf": ("np_matching_plugin", "/dev_flash/vsh/module/np_matching_plugin.sprx",
        0x0b680000, "7159970c611eef17e5d6b80a2a0139499030af175f4901b7a350cb01c1571abb",
        10000),
    "np_multisignin_plugin.elf": ("np_multisignin_plugin", "/dev_flash/vsh/module/np_multisignin_plugin.sprx",
        0x0b690000, "3f223afb4001f6283c2c8fea1e4eb07bb8f55ad2e461c4a91167bd4414ffc37f",
        20000),
    "pesm_plugin.elf": ("pesm_plugin", "/dev_flash/vsh/module/pesm_plugin.sprx",
        0x0b6a0000, "87bee963a4e0b77f6eaf6a391b2d90cae97e2a21ddf16b472a13c487283affdc",
        10000),
    "photolist_plugin.elf": ("photolist_plugin", "/dev_flash/vsh/module/photolist_plugin.sprx",
        0x0b6b0000, "badac365cbc66fcc4e6ae52fd43f450003928a04378911c4082cb9a0603d5832",
        10000),
    "screenshot_plugin.elf": ("screenshot_plugin", "/dev_flash/vsh/module/screenshot_plugin.sprx",
        0x0b6c0000, "2988becc5c90a2db55e0ea5dbb1765373d97940df7159fd00e7c3022457c6b64",
        10000),
    "thumthum_plugin.elf": ("thumthum_plugin", "/dev_flash/vsh/module/thumthum_plugin.sprx",
        0x0b6d0000, "99294d91e5cbfe07665c413271b294658750e30524b7737197ced77d29be8638",
        20000),
    "upload_util.elf": ("upload_util", "/dev_flash/vsh/module/upload_util.sprx",
        0x0b6e0000, "2489ca8171c57d6f39c4b09de3c578c4b34dbb6e76b22d086b91adb0da5acdb2",
        10000),
    "user_info_plugin.elf": ("user_info_plugin", "/dev_flash/vsh/module/user_info_plugin.sprx",
        0x0b6f0000, "7f08d74e27d9def9664a7e1b21ea9ba7a1a3eadbbb3637960e41562dd4dde32b",
        10000),
    "vshatdl.elf": ("vshatdl", "/dev_flash/vsh/module/vshatdl.sprx",
        0x0c040000, "f37ae008fc27425cedc96ab5f0acfcafcb6fdf9fab807ec877f9d724e766f3cb",
        10000),
    "vshpodl.elf": ("vshpodl", "/dev_flash/vsh/module/vshpodl.sprx",
        0x0c050000, "52f3bb42b17c2e3a9c5589e7c5292e753c1a21f70aa2fd5364d182f1ebd84150",
        10000),
    "x3_gntoc.elf": ("x3_gntoc", "/dev_flash/vsh/module/x3_gntoc.sprx",
        0x0c060000, "c4154a9bfba23e76c15718ff4a58ce83584e5e82a8186d71934123cc42d5199d",
        20000),
    "faust_widget.elf": ("faust_widget", "/dev_flash/vsh/module/faust_widget.sprx",
        0x0f620000, "d2a41d6ea20d29327384067942b6acf1765036cc0f94c0fc1176c2940ca8bbfa",
        2000000),
    "avc_plugin.elf": ("avc_plugin", "/dev_flash/vsh/module/avc_plugin.sprx",
        0x08430000, "3ae9a369ae143c8c01ca552b2d2b595fbf95b16860d93319cb3b4ac9cd59d338",
        2000000),
    "libavcenc_small.elf": ("libavcenc_small", "/dev_flash/sys/external/libavcenc_small.sprx",
        0x0fc20000, "96c21a389ed71a3f814de2416a45aaba59870b39eb53c944e8292bee5b016985",
        2000000),
    "webrender_plugin.elf": ("webrender_plugin", "/dev_flash/vsh/module/webrender_plugin.sprx",
        0x090d0000, "e3baaa6ae7ee1770f203c3744a464e621e683f99476f7ed75b444dca7541ecec",
        2000000),
    "libsjvtd.elf": ("libsjvtd", "/dev_flash/sys/external/libsjvtd.sprx",
        0x092c0000, "708688bb1741abd4ecdf3f553cb2468d299189e89356c248da5e182e85c8f7c3",
        2000000),
    "regcam_plugin.elf": ("regcam_plugin", "/dev_flash/vsh/module/regcam_plugin.sprx",
        0x0b1d0000, "319d892e21c9900edfe8427b3b27eaef0f22ea9f222441af57c5d802c66d5104",
        2000000),
    "newstore_plugin.elf": ("newstore_plugin", "/dev_flash/vsh/module/newstore_plugin.sprx",
        0x082f0000, "d06b8d4650dfc5d01e6e36cf9cfd4641f42cbca4d287dcff358d46f8c47276c2",
        2000000),
    "autodownload_plugin.elf": ("autodownload_plugin", "/dev_flash/vsh/module/autodownload_plugin.sprx",
        0x0d300000, "69d426cb1e5d11cdbd598bf9e412ec080f69c46f76366acc8ba9055b5b824d8f",
        2000000),
    "webbrowser_plugin.elf": ("webbrowser_plugin", "/dev_flash/vsh/module/webbrowser_plugin.sprx",
        0x08630000, "cb98304125d0c05d51f3c9b9fbbc3eb6363cf99b294fe3ff6bf1cdf6a89e29ff",
        2000000),
    "libm4venc.elf": ("libm4venc", "/dev_flash/sys/external/libm4venc.sprx",
        0x08720000, "b3c3300df8646c16ca412ac1edf20c845cddc09e154cf697162758f098018a47",
        2000000),
    "avc_util.elf": ("avc_util", "/dev_flash/vsh/module/avc_util.sprx",
        0x08820000, "eab29b1e070146c6e38bb8c48305d14dd10f2d6d482e055f32cd94e44e9d4df7",
        2000000),
    "avc2_game_plugin.elf": ("avc2_game_plugin", "/dev_flash/vsh/module/avc2_game_plugin.sprx",
        0x08b20000, "e0a1aa17d509bde6adfa0db0c4df711b98265dbf0f41fb12c8a929c83c1b3072",
        2000000),
    "avc2_text_plugin.elf": ("avc2_text_plugin", "/dev_flash/vsh/module/avc2_text_plugin.sprx",
        0x08c50000, "314bcdb543a994b9181aac23c4b2aa5703a52ec54dbdea6d24c4ce617ab00760",
        2000000),
    "libm2aacdec.elf": ("libm2aacdec", "/dev_flash/sys/internal/libm2aacdec.sprx",
        0x09620000, "f66fb481902f6a099a3f5561a8d89eb5b7cb3c7fe79d02a558b2fa1412a80a04",
        2000000),
    "libvpost.elf": ("libvpost", "/dev_flash/sys/internal/libvpost.sprx",
        0x09730000, "ae23adc74c319da8b552264187293f6f76e34387193b1d37665c1eb96c285db8",
        2000000),
    "edy_plugin.elf": ("edy_plugin", "/dev_flash/vsh/module/edy_plugin.sprx",
        0x096a0000, "42d8f5544def435e444eae517fa530468b3dd2e41a3c93b656e82b8332d0bd19",
        2000000),
    "libapostsrc.elf": ("libapostsrc", "/dev_flash/sys/internal/libapostsrc.sprx",
        0x08bb0000, "75ebf643f1397f07e20da34133c4e6b1940ea72be76147d52884c02e036c7bfc",
        2000000),
    "libavchatjpgdec.elf": ("libavchatjpgdec", "/dev_flash/sys/external/libavchatjpgdec.sprx",
        0x087d0000, "7ee9099151b3a6a02b8a10261d782e630db48723051475f2f9513394b7edc4aa",
        2000000),
    "libcelpenc.elf": ("libcelpenc", "/dev_flash/sys/external/libcelpenc.sprx",
        0x088c0000, "8038cd6f6b62e66e86198a10e5dfa905b5c9f8aaa7a317a8d0c7412796e97723",
        2000000),
    "libcelpdec.elf": ("libcelpdec", "/dev_flash/sys/external/libcelpdec.sprx",
        0x08ce0000, "2c0aeda64b2d53732d2e0e9b462f325b07237db79e8a3b123cf8c28dad05e04c",
        2000000),
    "libmic.elf": ("libmic", "/dev_flash/sys/external/libmic.sprx",
        0x093e0000, "3d0d8bec428736f19a31532e46aa25dcf6ede41f95d4d56a2a0e201d42917f80",
        2000000),
    "libvoice_internal.elf": ("libvoice_internal", "/dev_flash/sys/internal/libvoice_internal.sprx",
        0x097b0000, "a40871bd6c651a6374a3eb8b92d7a79888020c85bf5d4803db0cc9c1661432da",
        2000000),
    "libcamera.elf": ("libcamera", "/dev_flash/sys/external/libcamera.sprx",
        0x097d0000, "65e43294492761bc627001d0c4f825a074cf0a122ecd1514cb3decd49afa21c2",
        2000000),
    "print_canon_library.elf": ("print_canon_library", "/dev_flash/vsh/module/print_canon_library.sprx",
        0x0d8f0000, "61c20d3293bbcb53a85497be1a79c632f545df0b6e7b1aea8c6e75de5ade33fa",
        2000000),
    "libsvc1d.elf": ("libsvc1d", "/dev_flash/sys/external/libsvc1d.sprx",
        0x09820000, "26c899bf25ab6d05fa428a432f120052bdfe587bc8c9e26a4f38feaa74db98b6",
        2000000),
    "qgl_gaia_app.elf": ("qgl_gaia_app", "/dev_flash/vsh/module/qgl_gaia_app.sprx",
        0x09930000, "7dfac73a765a2bb2bb7a9cadb8faa7fd03546184641ee69a48204b0bd0bd2a26",
        2000000),
    "libgem.elf": ("libgem", "/dev_flash/sys/external/libgem.sprx",
        0x09a40000, "f14422fa664fa789a0af29d46dead598744a29d73c8f36ba15e4048e6c210f4d",
        2000000),
    "explore_plugin_ft.elf": ("explore_plugin_ft", "/dev_flash/vsh/module/explore_plugin_ft.sprx",
        0x09b40000, "7b1e2d222647118c49673098d267223b0ca13f725f4923df63a0d0a2a3be039e",
        2000000),
    "explore_plugin_np.elf": ("explore_plugin_np", "/dev_flash/vsh/module/explore_plugin_np.sprx",
        0x09e30000, "2458c32b29728ea77070d48faaf87aea350f6a09e67fa4128f04295d52ee11cd",
        2000000),
    "explore_plugin_game.elf": ("explore_plugin_game", "/dev_flash/vsh/module/explore_plugin_game.sprx",
        0x09f40000, "789ca04f6704b972e5acd80acab7ac1d944e3091f8060f7abd6ef23060da8f27",
        2000000),
    "print_epson_library.elf": ("print_epson_library", "/dev_flash/vsh/module/print_epson_library.sprx",
        0x0a020000, "50030e7f1f95d3dc214e95dfe7aa96780f577175a91be0afa3011c3d9e9840cf",
        2000000),
    "rec_plugin.elf": ("rec_plugin", "/dev_flash/vsh/module/rec_plugin.sprx",
        0x0a120000, "2bd58ebada46c09151755a773a894f2f98350175bbb62de6ee8f6d36b20e08c9",
        2000000),
    "libmp3sdec.elf": ("libmp3sdec", "/dev_flash/sys/internal/libmp3sdec.sprx",
        0x0a220000, "0f35d0df270fce507c25931456d44dfcdf206619aca72d0bfa38d63e787ce447",
        2000000),
    "libaacenc.elf": ("libaacenc", "/dev_flash/sys/external/libaacenc.sprx",
        0x0a1a0000, "647edfbe8acaa772ae46f3916658e2af1bfc3a74b0fc5afd1cca85a1972d242b",
        2000000),
    "libdivxdec.elf": ("libdivxdec", "/dev_flash/sys/external/libdivxdec.sprx",
        0x0a290000, "82de7e51655b72cd393ee89d36920479628324d604fab4dfcb667ab7ce9542d8",
        2000000),
    "libsmvd2.elf": ("libsmvd2", "/dev_flash/sys/external/libsmvd2.sprx",
        0x0a340000, "cb5a922910c390d847a6fd0a00526eba432c71827c8f1137a6055ef44b4527cc",
        2000000),
    "podl_plugin.elf": ("podl_plugin", "/dev_flash/vsh/module/podl_plugin.sprx",
        0x0a3a0000, "9a7068bfd41357bd1797208ceb49e49f361009838d31715f52735e64a5b101f0",
        2000000),
    "libmp3enc.elf": ("libmp3enc", "/dev_flash/sys/internal/libmp3enc.sprx",
        0x0a0b0000, "6cb1a3dff534b9414c7b49aba73be92d90f9b4461f2495e4a085b98df76c7124",
        2000000),
    "libatxenc.elf": ("libatxenc", "/dev_flash/sys/internal/libatxenc.sprx",
        0x0a420000, "476d3d6204a14848bb052472448d27a8ad4721d56a8288d89f8734e227c973c8",
        2000000),
    "libl10n.elf": ("libl10n", "/dev_flash/sys/external/libl10n.sprx",
        0x0a470000, "a1ea7ef68a58e919b66016be89f4ce95444859b63509c4ad08831310afdbcd2c",
        2000000),
    "ps3_savedata_plugin_psp.elf": ("ps3_savedata_plugin_psp", "/dev_flash/vsh/module/ps3_savedata_plugin_psp.sprx",
        0x0a790000, "ef7e744618feb03058c7979e3a885ecbde5be7f09a4ec3bb844965f709ae500e",
        2000000),
    "libdivx311dec.elf": ("libdivx311dec", "/dev_flash/sys/internal/libdivx311dec.sprx",
        0x0a4c0000, "fb6c401109c18c7b5bcf64e11ab58c4a59a61f7be3dbccd064f6a5e01f523c00",
        2000000),
    "libm4aacdec2chmod.elf": ("libm4aacdec2chmod", "/dev_flash/sys/internal/libm4aacdec2chmod.sprx",
        0x0a6c0000, "ff7d58a14859e9d95a03bd51a2f9f2b185141ec9aa64d16546660f823d6d4bbd",
        2000000),
    "libchnnlsv.elf": ("libchnnlsv", "/dev_flash/sys/internal/libchnnlsv.sprx",
        0x0a930000, "baa7adc42c0c7fb69ca410a661f969178623f5636c2790b4c1c902a4e7e31eb9",
        2000000),
    "print_dlna_library.elf": ("print_dlna_library", "/dev_flash/vsh/module/print_dlna_library.sprx",
        0x0a970000, "cc88cd7b7196b358a42cb39a7525fe22fc6df5c81d63b121445b69a7b720bdde",
        2000000),
    "libm2bcdec.elf": ("libm2bcdec", "/dev_flash/sys/external/libm2bcdec.sprx",
        0x0a9b0000, "55abf056a958cd7e0df6f22ccf3c38be290dc4270ed7e018f8adab3e1947451e",
        2000000),
    "msmw1_aaconly.elf": ("msmw1_aaconly", "/dev_flash/vsh/module/msmw1_aaconly.sprx",
        0x0ad40000, "1ef09ebbdcd07005daf2f5e76e68343d6effb5a2c9166561e8a842f582fc463d",
        2000000),
    "xmb_ingame.elf": ("xmb_ingame", "/dev_flash/vsh/module/xmb_ingame.sprx",
        0x0ad70000, "ed29d7ff470198317ac303939506b3276ee7a18d10a96cfc845ce421bc4f06f3",
        2000000),
    "msmw1_atraconly.elf": ("msmw1_atraconly", "/dev_flash/vsh/module/msmw1_atraconly.sprx",
        0x0ada0000, "b0abd08c9259a1e602e39e0653f2e35e623fd13f89b6eeb1f4f700e3fafec09a",
        2000000),
    "libasfparser.elf": ("libasfparser", "/dev_flash/sys/internal/libasfparser.sprx",
        0x0add0000, "10153b0e306f17d26452320ad28e5da040c345dcc70a3b571004698477306c9c",
        2000000),
    "libasfparser2_astd.elf": ("libasfparser2_astd", "/dev_flash/sys/external/libasfparser2_astd.sprx",
        0x0ae30000, "581ba89d457dfe8a5f027440ff6ab780b0f2cb4f55a1b100106fc01950b82288",
        2000000),
    "libat3enc.elf": ("libat3enc", "/dev_flash/sys/internal/libat3enc.sprx",
        0x09ee0000, "0c76468dbd64d8016abd0ce7e226db733dd1d837d84da1ab45d96ab7785da487",
        2000000),
    "xcbcontentop.elf": ("xcbcontentop", "/dev_flash/vsh/module/xcbcontentop.sprx",
        0x0a7e0000, "d67de21ccb987d4c46a1ad50b3310323ebd47b1d9e36607ccbaeb788fe4e9119",
        2000000),
    "libusbd.elf": ("libusbd", "/dev_flash/sys/external/libusbd.sprx",
        0x0a9e0000, "eae5545faec946d711ad29cbf331116f46d5766703e2efc326616b6c42479d90",
        2000000),
    "np_trophy_ingame.elf": ("np_trophy_ingame", "/dev_flash/vsh/module/np_trophy_ingame.sprx",
        0x0ae60000, "d3a7b7e3dfa362552f92da6ddfa406fefe8c0b9a79cddd47f04629d90b7fbd4e",
        2000000),
    "ingame_manual_plugin.elf": ("ingame_manual_plugin", "/dev_flash/vsh/module/ingame_manual_plugin.sprx",
        0x0ae80000, "c8281812d48d5be885050e3ff46394235afd320768315e9160dc149c7c0b1b6c",
        2000000),
    "game_indicator_plugin.elf": ("game_indicator_plugin", "/dev_flash/vsh/module/game_indicator_plugin.sprx",
        0x0aea0000, "1e1b04ae2b0525070d76563a4fdc51e2ac2a03daaf2b65453000b2d02bca642c",
        2000000),
    "silk.elf": ("silk", "/dev_flash/vsh/module/silk.sprx",
        0x01000000, "a8a554efdb5897cf575cfbdfe47ce1204a0398256d20b72f38f82d86e1d826d8",
        2000000),
    "silk_nas.elf": ("silk_nas", "/dev_flash/vsh/module/silk_nas.sprx",
        0x01930000, "e52612a88911c0d536c787d08181ce0ac68d19401057cf8470782ae74dff2381",
        2000000),
    "silk_npflashplayer9.elf": ("silk_npflashplayer9", "/dev_flash/vsh/module/silk_npflashplayer9.sprx",
        0x021f0000, "6bf331db024d5246ed9b7e96919ed77da77598183c57a6c8a40da117af5230fe",
        2000000),
    "silk_npflashplayer.elf": ("silk_npflashplayer", "/dev_flash/vsh/module/silk_npflashplayer.sprx",
        0x027d0000, "32c875ae6ceaf04b4259ddd1c02067338deda2664890d31fef8ae6e44cb19290",
        2000000),
    "videoeditor_plugin.elf": ("videoeditor_plugin", "/dev_flash/vsh/module/videoeditor_plugin.sprx",
        0x02a20000, "db8773c2e6f07de58190cb9ee61ba7bcc2f63edfa43686fa2f96dadfaa2fbf1c",
        2000000),
    "libavcenc.elf": ("libavcenc", "/dev_flash/sys/external/libavcenc.sprx",
        0x03230000, "8aad5cbdcd841989d5e132d08af73ce5a7015710fede0b3b218f5173aa72a441",
        2000000),
    "libsail_rec.elf": ("libsail_rec", "/dev_flash/sys/external/libsail_rec.sprx",
        0x033f0000, "6ec5a6b04ca8f36dfbdda35b7eb81fce342953291b7c59c97b63cfa7f493de0e",
        2000000),
    "libsail.elf": ("libsail", "/dev_flash/sys/external/libsail.sprx",
        0x034f0000, "ac33b80980d45113d887c868ff02619dc145e8a80bc102749a31fbd750431bbb",
        2000000),
    "libvpost2.elf": ("libvpost2", "/dev_flash/sys/external/libvpost2.sprx",
        0x03530000, "a2abb182353afb44ba1aec43c8b9116e5d973ed4557717259ed6d3300e6b9c97",
        2000000),
    "libmp4.elf": ("libmp4", "/dev_flash/sys/external/libmp4.sprx",
        0x03480000, "65b402c1972d7ffce19dc2ea8712b14f59690e976d6dc757c9ee10b2a2cadfe5",
        2000000),
    "libm4hdenc.elf": ("libm4hdenc", "/dev_flash/sys/external/libm4hdenc.sprx",
        0x035b0000, "53949bf61ca9dbef81456cf46d6a0c4e35ee0b99929ca03d3a1c09ffb7939a78",
        2000000),
    "libapostsrc_mini.elf": ("libapostsrc_mini", "/dev_flash/sys/external/libapostsrc_mini.sprx",
        0x035f0000, "d3de6b8e739b4d762ee152bcb34c5bda6ed42875f908019f621e03d4a0acf209",
        2000000),
    "libsail_avi.elf": ("libsail_avi", "/dev_flash/sys/external/libsail_avi.sprx",
        0x03620000, "6f492d85a86d9246908d11859e210abd46c6b7e8ff6b365e80eb3226c17a4cb5",
        2000000),
    "silk_base.elf": ("silk_base", "/dev_flash/vsh/module/silk_base.sprx",
        0x03700000, "71892a845d701ee394b9287598510d6de8e437b018ae83b5df98024cc938a164",
        5000000),
    "silk_webkit.elf": ("silk_webkit", "/dev_flash/vsh/module/silk_webkit.sprx",
        0x04800000, "618834d14bbbc873117e68282206ead7b4d6717635fc785c8cc806dcb6a31f33",
        5000000),
    "silk_wk.elf": ("silk_wk", "/dev_flash/vsh/module/silk_wk.sprx",
        0x05700000, "ce29ff7b29ef7437ab7c5b372beef6636d17515b367e1850829d6f77a7221ad4",
        2000000),
    "silk_mrcommon.elf": ("silk_mrcommon", "/dev_flash/vsh/module/silk_mrcommon.sprx",
        0x06000000, "d17e1d466168d94f591a29c36421315b2434f2346847b0eda257324cb7d3d1b1",
        50000),
    "silk_mrserver.elf": ("silk_mrserver", "/dev_flash/vsh/module/silk_mrserver.sprx",
        0x06040000, "addac56c8799fa34d7667bd325c9a9c3a68a89c5ec904dbc485ee614deb38224",
        50000),
    "ycon_manual_plugin.elf": ("ycon_manual_plugin", "/dev_flash/vsh/module/ycon_manual_plugin.sprx",
        0x0c070000, "e9fa76c55543916d0435198103209a5fbb96d2df65e5318d6e4d7af333b2134b",
        10000),
}


POLLING = {
    "lwz", "lhz", "lbz", "ld", "lwarx", "ldarx", "lwzx", "lhzx", "lbzx", "ldx", "cmpw", "cmpwi", "cmplw", "cmplwi",
    "cmpd", "cmpdi", "cmpld", "cmpldi", "rlwinm", "rldicl", "extsw", "or", "eieio", "sync", "lwsync", "isync", "nop",
}


def spin_branches(instructions):
    """The branches that repeat a loop which only looks at memory that another thread will change, such as a wait
    for a spinlock. On a PS3 the other hardware thread runs meanwhile. Here one thread runs at a time, so these
    loops must let the others run."""
    by_address = {instruction.addr: instruction for instruction in instructions}
    found = set()
    for branch in by_address.values():
        if branch.raw >> 26 != 16 or branch.raw & 3 or not branch.raw >> 21 & 4:
            continue  # a conditional branch that does not count
        distance = (branch.raw & 0xfffc) - (branch.raw << 1 & 0x10000)
        if not -40 <= distance < 0:
            continue
        body = [by_address.get(address) for address in range(branch.addr + distance, branch.addr, 4)]
        if any(insn is None or insn.mnemonic not in POLLING for insn in body):
            continue
        written, addressed = set(), set()
        for insn in body:
            registers = re.findall(r"\br\d+\b", insn.operands)
            if insn.mnemonic.startswith("cmp") or not registers:
                continue
            written.add(registers[0])
            if insn.mnemonic.startswith("l"):
                addressed.update(registers[1:])
        if addressed and not addressed & written:
            found.add(branch.addr)
    return found


class LiftImage:
    def __init__(self, vsh):
        self.vsh = vsh
        self.modules = []
        self.executable_sections = list(vsh.executable_sections)

    def add_module(self, module, base, data):
        start, size = module.text_extent()
        self.modules.append((base, data))
        self.executable_sections.append((base + start, base + start + size))

    def read(self, address, size):
        for base, data in self.modules:
            offset = address - base
            if 0 <= offset and offset + size <= len(data):
                return data[offset:offset + size]
        return self.vsh.read(address, size)

    def u32s(self, address, count):
        return struct.unpack(f">{count}I", self.read(address, count * 4))


PRX_BYTES = r'''// As an array of numbers, this would take a compiler more memory than most machines have.
#ifdef _WIN32
asm(".section .rdata,\"dr\"\n"
#else
asm(".section .rodata\n"
#endif
    ".balign 16\n.globl vsh_prx_bytes\nvsh_prx_bytes:\n.incbin \"@PATH@\"\n.text\n");
extern "C" const uint8_t vsh_prx_bytes[];
'''


def prx_images_source(prepared, blob):
    """The module table, and the bytes of all modules, which belong in the file blob."""
    entries = []
    contents = bytearray()
    for name, guest_path, module, base, data, layout in prepared:
        exports, export_size, imports, import_size, lifecycle = layout
        segments = ", ".join(f"{{0x{base + address:08x}u, {size}u}}"
                             for _, address, _, size in module.loads)
        entries.append(
            f'        {{"{name}", "{guest_path}", vsh_prx_bytes + {len(contents)}, 0x{base:08x}u, {{{segments}}}, '
            f'0x{exports:08x}u, {export_size}u, 0x{imports:08x}u, {import_size}u, '
            f"{lifecycle['start']['descriptor']}u, {lifecycle['stop']['descriptor']}u}},"
        )
        contents += data
        contents += bytes(-len(contents) % 16)
    lines = ['#include "vsh_prx.h"', ""]
    if entries:
        lines.append(f"// SHA-256 of the bytes: {hashlib.sha256(contents).hexdigest()}")
        lines.append(PRX_BYTES.replace("@PATH@", blob.resolve().as_posix()))
    lines.append('extern "C" const PrxModuleImage *vsh_aot_prx_modules(size_t *count) {')
    if entries:
        lines.append("    static const PrxModuleImage modules[] = {")
        lines.extend(entries)
        lines.append("    };")
        lines.append("    if (count) *count = sizeof(modules) / sizeof(modules[0]);")
        lines.append("    return modules;")
    else:
        lines.append("    if (count) *count = 0;")
        lines.append("    return nullptr;")
    lines.append("}")
    return "\n".join(lines) + "\n", bytes(contents)


def prx_exports(module, data, base):
    exp_top, exp_end = struct.unpack_from(">II", module.data, module.modinfo_off + 0x24)
    fn_out = {}
    var_out = {}
    off = exp_top
    while off < exp_end:
        size = data[off]
        if size < 28:
            break
        funcs, vars_ = struct.unpack_from(">HH", data, off + 6)
        name_ptr, nids_ptr, addrs_ptr = struct.unpack_from(">III", data, off + 16)
        if name_ptr and nids_ptr and addrs_ptr:
            name_off = name_ptr - base
            name_end = data.find(b"\0", name_off)
            lib = data[name_off:name_end].decode("ascii", errors="ignore")
            for i in range(funcs):
                nid, = struct.unpack_from(">I", data, (nids_ptr - base) + i * 4)
                val, = struct.unpack_from(">I", data, (addrs_ptr - base) + i * 4)
                fn_out[(lib, nid)] = val
            for i in range(funcs, funcs + vars_):
                nid, = struct.unpack_from(">I", data, (nids_ptr - base) + i * 4)
                val, = struct.unpack_from(">I", data, (addrs_ptr - base) + i * 4)
                var_out[(lib, nid)] = val
        off += size
    return fn_out, var_out


def _apply_stub_chain(data, base, stub_ptr, target):
    patched = 0
    pos = stub_ptr - base
    while pos + 12 <= len(data):
        rel_type, patch_addr, addend = struct.unpack_from(">III", data, pos)
        if rel_type == 0:
            break
        pos += 12
        if patch_addr < base:
            continue
        poff = patch_addr - base
        val = (target + addend) & 0xffffffff
        if rel_type == 1 and poff + 4 <= len(data):
            struct.pack_into(">I", data, poff, val)
            patched += 1
        elif rel_type == 4 and poff + 2 <= len(data):
            struct.pack_into(">H", data, poff, val & 0xffff)
            patched += 1
        elif rel_type == 6 and poff + 2 <= len(data):
            struct.pack_into(">H", data, poff, ((val + 0x8000) >> 16) & 0xffff)
            patched += 1
    return patched


def apply_prx_var_imports(module, data, base, var_providers, fn_providers):
    imp_top, imp_end = struct.unpack_from(">II", module.data, module.modinfo_off + 0x2c)
    patched = 0
    off = imp_top
    while off < imp_end:
        size = data[off]
        if size < 36:
            break
        flags, funcs, vars_ = struct.unpack_from(">HHH", data, off + 4)
        name_ptr, fnid_ptr, _, vnid_ptr, vstub_ptr = struct.unpack_from(">IIIII", data, off + 16)
        if name_ptr:
            name_off = name_ptr - base
            name_end = data.find(b"\0", name_off)
            lib = data[name_off:name_end].decode("ascii", errors="ignore")
            if vars_ and vnid_ptr and vstub_ptr:
                for i in range(vars_):
                    nid, = struct.unpack_from(">I", data, (vnid_ptr - base) + i * 4)
                    stub_ptr, = struct.unpack_from(">I", data, (vstub_ptr - base) + i * 4)
                    target = var_providers.get((lib, nid))
                    if target is not None and stub_ptr and stub_ptr >= base:
                        patched += _apply_stub_chain(data, base, stub_ptr, target)
            if (flags & 0x2000) and funcs and fnid_ptr:
                freloc_ptr = fnid_ptr + funcs * 4
                for i in range(funcs):
                    nid, = struct.unpack_from(">I", data, (fnid_ptr - base) + i * 4)
                    stub_ptr, = struct.unpack_from(">I", data, (freloc_ptr - base) + i * 4)
                    target = fn_providers.get((lib, nid))
                    if target is not None and stub_ptr and stub_ptr >= base:
                        patched += _apply_stub_chain(data, base, stub_ptr, target)
        off += size
    return patched


PRX_IMPORT_STUB_RE = re.compile(
    r"void (func_[0-9A-F]{8})\(ppu_context\* __restrict ctx\) \{\n"
    r"ctx->gpr\[12\] = \(int64_t\)\(int32_t\)\(0\);\n"
    r"ctx->gpr\[12\] = ctx->gpr\[12\] \| \(\(uint64_t\)0x([0-9A-Fa-f]+) << 16\);\n"
    r"ctx->gpr\[12\] = vm_read32\(ctx->gpr\[12\] \+ (-?0x[0-9A-Fa-f]+)\);\n"
    r"vm_write64\(ctx->gpr\[1\] \+ 0x28, ctx->gpr\[2\]\);\n"
    r"ctx->gpr\[0\] = ctx->lr;\n"
    r"vm_write64\(ctx->gpr\[1\] \+ 0x20, ctx->gpr\[0\]\);\n"
    r"ctx->gpr\[0\] = vm_read32\(ctx->gpr\[12\] \+ 0x0\);\n"
    r"ctx->gpr\[2\] = vm_read32\(ctx->gpr\[12\] \+ 0x4\);\n"
    r"ctx->ctr = ctx->gpr\[0\];\n"
    r"ctx->cia = 0x[0-9a-f]+u; ctx->lr = 0x([0-9A-F]+); ps3_indirect_call\(ctx\); DRAIN_TRAMPOLINE\(ctx\);\n"
    r"b_[0-9A-F]+: ;\n"
    r"ctx->gpr\[0\] = vm_read64\(ctx->gpr\[1\] \+ 0x20\);\n"
    r"ctx->lr = ctx->gpr\[0\];\n"
    r"ctx->gpr\[2\] = vm_read64\(ctx->gpr\[1\] \+ 0x28\);\n"
    r"return;\n"
    r"\}"
)

# Targets intercepted by ps3_indirect_call in src/vsh_aot.cpp (must stay indirect).
HOOKED_PRX_TARGETS = {0x08f10e4c, 0x08f11060}


def collect_prx_import_slots(module, data, base, fn_providers):
    """Map PRX OPD-pointer import slot addresses to resolved target OPD addresses."""
    imp_top, imp_end = struct.unpack_from(">II", module.data, module.modinfo_off + 0x2c)
    slots = {}
    off = imp_top
    while off < imp_end:
        size = data[off]
        if size < 36:
            break
        _, funcs, _ = struct.unpack_from(">HHH", data, off + 4)
        name_ptr, fnid_ptr, fstub_ptr, _, _ = struct.unpack_from(">IIIII", data, off + 16)
        if name_ptr and funcs and fnid_ptr and fstub_ptr:
            name_off = name_ptr - base
            name_end = data.find(b"\0", name_off)
            lib = data[name_off:name_end].decode("ascii", errors="ignore")
            for i in range(funcs):
                nid, = struct.unpack_from(">I", data, (fnid_ptr - base) + i * 4)
                target_opd = fn_providers.get((lib, nid))
                if target_opd is not None:
                    slots[(fstub_ptr + i * 4) & 0xffffffff] = target_opd
        off += size
    return slots


def devirtualize_prx_stubs(body, direct_stubs):
    """Replace statically resolved PRX import stubs with direct C++ calls."""
    if not direct_stubs:
        return body, 0
    count = 0

    def repl(match):
        nonlocal count
        fn_name, hi_hex, lo_hex, ret_hex = match.groups()
        slot = ((int(hi_hex, 16) << 16) + int(lo_hex, 16)) & 0xffffffff
        resolved = direct_stubs.get(slot)
        if resolved is None:
            return match.group(0)
        target_code, target_toc = resolved
        count += 1
        return (
            f"void {fn_name}(ppu_context* __restrict ctx) {{\n"
            f"vm_write64(ctx->gpr[1] + 0x28, ctx->gpr[2]);\n"
            f"vm_write64(ctx->gpr[1] + 0x20, ctx->lr);\n"
            f"ctx->gpr[2] = 0x{target_toc:08x}u;\n"
            f"ctx->lr = 0x{ret_hex}u;\n"
            f"func_{target_code:08X}(ctx); DRAIN_TRAMPOLINE(ctx);\n"
            f"ctx->lr = vm_read64(ctx->gpr[1] + 0x20);\n"
            f"ctx->gpr[2] = vm_read64(ctx->gpr[1] + 0x28);\n"
            f"return;\n"
            f"}}"
        )

    return PRX_IMPORT_STUB_RE.sub(repl, body), count


def prepare_prx_module(image, vsh, path, prx_type, providers, preloaded=None):
    info = KNOWN_PRX.get(path.name)
    if not info:
        raise ValueError(f"unsupported PRX module {path.name}")
    name, guest_path, base, expected_sha256, budget = info
    if preloaded is not None:
        module, data = preloaded
    else:
        module = prx_type(path)
        if expected_sha256 and hashlib.sha256(module.data).hexdigest() != expected_sha256:
            raise ValueError(f"{name} ELF differs from the retail 4.93 module")
        if len(module.loads) != 2:
            raise ValueError(f"expected text and data segments in {name}")
        data, _ = ds_relocations(module, base)
    layout = boot_utility_layout(module, data, base)
    _, _, module_exports, module_imports = module.parse_modinfo(data, base)
    image.add_module(module, base, data)
    entries = {
        addr for addr in (
            int(layout[4]["start"]["entry"], 16),
            int(layout[4]["stop"]["entry"], 16),
        ) if addr
    }
    if name == "libfs_utility2":
        entries.update(
            image.u32s(int(descriptor, 16), 1)[0]
            for library in module_exports.values()
            for descriptor in library.values()
        )
    if name == "sys_audio":
        toc = base + struct.unpack_from(">I", module.data, module.modinfo_off + 0x20)[0]
        end, = struct.unpack_from(">I", data, toc - 0x7fe0 - base)
        for index in range(1, 257):
            descriptor, = struct.unpack_from(">I", data, end - index * 4 - base)
            if descriptor == 0xffffffff:
                break
            code, _ = struct.unpack_from(">II", data, descriptor - base)
            entries.add(code)
        text_start, text_size = module.text_extent()
        for off in range(0, len(data) - 7, 4):
            code, fn_toc = struct.unpack_from(">II", data, off)
            if fn_toc == toc and base + text_start <= code < base + text_start + text_size and code % 4 == 0:
                entries.add(code)
        entries.update(
            image.u32s(int(descriptor, 16), 1)[0]
            for library in module_exports.values()
            for descriptor in library.values()
        )
        entries.update((
            0x089009d4, 0x089009e0, 0x089009f4, 0x08900a08, 0x08900a64,
            0x08900ac8, 0x08900b18, 0x08900c14, 0x08900c1c, 0x08900d64,
            0x0890117c, 0x089011f4, 0x089012a8, 0x089014a0, 0x0890155c,
            0x0890165c, 0x089017e0, 0x08901884, 0x0890193c, 0x08901e58,
            0x08901ea0, 0x08901f30, 0x08901f84, 0x08903950, 0x08904dec,
            0x08905ce8, 0x08905cec, 0x08905d14, 0x08905d44, 0x08905d84,
            0x08918dac, 0x0891e6d0, 0x089244ac, 0x089298c0, 0x08929920,
            0x0892d580, 0x0893ca70, 0x08952b04, 0x089561c0,
        ))
    elif name != "libfs_utility2":
        toc = base + struct.unpack_from(">I", module.data, module.modinfo_off + 0x20)[0]
        text_start, text_size = module.text_extent()
        for off in range(0, len(data) - 7, 4):
            code, fn_toc = struct.unpack_from(">II", data, off)
            if fn_toc == toc and base + text_start <= code < base + text_start + text_size and code % 4 == 0:
                entries.add(code)
        entries.update(
            image.u32s(int(descriptor, 16), 1)[0]
            for library in module_exports.values()
            for descriptor in library.values()
        )
    for library, nids in module_imports.items():
        for nid in nids:
            provider = providers.get((library, int(nid, 16)))
            if provider is not None:
                entries.add(vsh.u32s(provider, 1)[0])
    return (name, guest_path, module, base, data, layout), entries, budget


def branch_successors(address, word):
    """Return (direct target, falls through, ends basic block)."""
    opcode, link = word >> 26, word & 1
    if opcode in (16, 18):
        width = 16 if opcode == 16 else 26
        delta = word & ((1 << width) - 4)
        if delta & (1 << (width - 1)):
            delta -= 1 << width
        target = delta if word & 2 else address + delta
        conditional = opcode == 16 and (word >> 21) & 0x14 != 0x14
        return target, bool(link or conditional), True
    if opcode == 19 and (word >> 1) & 0x3ff in (16, 528):
        conditional = (word >> 21) & 0x14 != 0x14
        return None, bool(link or conditional), True
    return None, True, False


def jtable_targets(image, bctr_addr):
    if bctr_addr < 8:
        return []
    # add rX, rA, rB; mtctr rX; bctr, with other instructions in between at most. The offsets follow the branch.
    before = image.u32s(bctr_addr - 24, 6) if bctr_addr >= 24 and any(
        start <= bctr_addr - 24 < end for start, end in image.executable_sections) else image.u32s(bctr_addr - 8, 2)
    before = list(before)
    register = None
    while before:
        word = before.pop()
        if register is None:
            if word & 0xfc1fffff == 0x7c0903a6:  # mtctr rX
                register = word >> 21 & 31
        elif word & 0xfc0007ff == 0x7c000214 and word >> 21 & 31 == register:
            break
    else:
        return []
    base = bctr_addr + 4
    if not any(start <= base and base + 4 <= end for start, end in image.executable_sections):
        return []
    first_rel, = struct.unpack(">i", image.read(base, 4))
    if first_rel == 0 or not (-0x40000 < first_rel < 0x40000) or first_rel % 4:
        return []
    min_fwd = base + first_rel if first_rel > 0 else base + 0x40000
    targets = set()
    off = 0
    while base + off < min_fwd:
        if not any(start <= base + off and base + off + 4 <= end
                   for start, end in image.executable_sections):
            break
        rel, = struct.unpack(">i", image.read(base + off, 4))
        if rel == 0 or not (-0x40000 < rel < 0x40000) or rel % 4:
            break
        t = base + rel
        if not any(start <= t and t + 4 <= end for start, end in image.executable_sections):
            break
        if rel > 0 and t < min_fwd:
            min_fwd = t
        targets.add(t)
        off += 4
    return sorted(targets)


class Marks:
    """Which instructions have been seen: a set of addresses with one byte for each word."""

    LIMIT = 0x10000000  # modules and VSH are below the heap

    def __init__(self, ranges=()):
        self.words = bytearray(self.LIMIT >> 2)
        for start, end in ranges:
            self.words[start >> 2:end >> 2] = b"\1" * ((end >> 2) - (start >> 2))

    def add(self, address):
        self.words[address >> 2] = 1

    def __contains__(self, address):
        return 0 <= address < self.LIMIT and self.words[address >> 2] != 0


def discover_blocks(image, fixed_ranges, seeds, instruction_limit, walk_fixed=False):
    fixed = Marks(fixed_ranges)
    leaders = set(seeds)
    pending = deque(seeds)
    discovered = {}
    visited_fixed = Marks()
    while pending and len(discovered) < instruction_limit:
        address = pending.popleft()
        if address in discovered or address in visited_fixed:
            continue
        in_fixed = address in fixed
        if in_fixed and not walk_fixed:
            continue
        if address % 4 or not any(start <= address and address + 4 <= end
                                  for start, end in image.executable_sections):
            continue
        word, = image.u32s(address, 1)
        target, follow, terminal = branch_successors(address, word)
        if in_fixed:
            visited_fixed.add(address)
        else:
            discovered[address] = terminal
        if follow:
            pending.append(address + 4)
            if terminal:
                leaders.add(address + 4)
        if target is not None:
            leaders.add(target)
            pending.append(target)
        elif word == 0x4e800420:  # bctr
            for jt in jtable_targets(image, address):
                leaders.add(jt)
                pending.append(jt)

    blocks = []
    for address in sorted(discovered):
        if not blocks or address != blocks[-1][1] or address in leaders or discovered[address - 4]:
            blocks.append((address, address + 4))
        else:
            blocks[-1] = (blocks[-1][0], address + 4)
    return blocks


def constructor_targets(image):
    # VSH's loop at 0x10618 follows the pointers backwards to the -1 sentinel.
    end, = image.u32s(0x6f5558 - 0x7fb0, 1)
    targets = []
    for index in range(1, 257):
        descriptor, = image.u32s(end - index * 4, 1)
        if descriptor == 0xffffffff:
            return targets
        code, toc = image.u32s(descriptor, 2)
        if toc != 0x6f5558 or not any(lo <= code < hi for lo, hi in image.executable_sections):
            raise ValueError(f"invalid constructor descriptor {descriptor:#x}")
        targets.append(code)
    raise ValueError("VSH constructor list has no terminator")


def fingerprint(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


LIFT_CACHE_VERSION = "v2"
_FORK_LIFT_CTX = None
_FORK_SHARD_CTX = None
_ADAPT_RE = re.compile(r"/\* missing continuation 0x([0-9A-F]+): halt \*/ return;")
_FN_REF_RE = re.compile(r'\bfunc_[0-9A-F]{8}\b')


def _adapt_code(code):
    """The runtime's own stops, in place of the lifter's."""
    if "missing continuation" not in code:
        return code
    return _ADAPT_RE.sub(r'vsh_aot_stop(ctx, 0x\1u, "unlifted continuation");', code)


def _format_lifted_body(lines, ft, has_ft_target, fuse_cr, jump_re):
    out = [f"    {bline}" if not bline.endswith(":") else bline for bline in fuse_cr(lines)]
    if ft:
        if has_ft_target:
            out.append(f"        {{ g_trampoline_fn = (void(*)(void*))func_{ft:08X}; return; }}")
        else:
            out.append(f'        vsh_aot_stop(ctx, 0x{ft:08X}u, "unlifted continuation");')
    text = _adapt_code("\n".join(out))
    succ = {int(target, 16) for target in jump_re.findall(text)}
    return succ, zlib.compress(text.encode(), 1)


def _lift_bucket_worker(item):
    bucket, branges, cpath = item
    CheckedLifter, disassemble_bytes, fuse_cr, jump_re, image, function_entries, spins = _FORK_LIFT_CTX
    wlifter = CheckedLifter()
    wlifter.function_entries = function_entries
    wlifter.spins = spins
    records = []
    for start, end in branges:
        fn = wlifter.lift_function(disassemble_bytes(image.read(start, end - start), start), start, end)
        _, follows, _ = branch_successors(end - 4, image.u32s(end - 4, 1)[0])
        ft = end if follows else 0
        has_ft = bool(ft and ft in function_entries)
        succ, packed_bytes = _format_lifted_body(fn.body_lines, ft, has_ft, fuse_cr, jump_re)
        records.append((fn.name, fn.start_addr, fn.end_addr, ft, has_ft, succ, packed_bytes))
    res = (records, wlifter.call_targets, wlifter.branch_targets)
    if cpath is not None:
        tmp = f"{cpath}.{os.getpid()}.tmp"
        try:
            with open(tmp, "wb") as cf:
                pickle.dump(res, cf, protocol=pickle.HIGHEST_PROTOCOL)
            os.replace(tmp, cpath)
        except Exception:
            try:
                os.unlink(tmp)
            except OSError:
                pass
    return bucket, res


def _emit_shard_worker(bucket):
    joiner, packed, buckets, direct_stubs, shard_preamble, shards_dir, cache_dir, preamble_hash, stubs_hash, lifter = _FORK_SHARD_CTX
    shard_name = f"shard_{bucket:04x}.cpp"
    shard_path = shards_dir / shard_name
    scache_path = None
    if cache_dir is not None:
        h = hashlib.sha256()
        h.update(LIFT_CACHE_VERSION.encode())
        h.update(preamble_hash)
        h.update(stubs_hash)
        h.update(struct.pack(">I", bucket))
        for members in buckets[bucket]:
            h.update(struct.pack(">I", len(members)))
            for m in members:
                h.update(struct.pack(">I", m))
                h.update(packed[m])
        scache_path = cache_dir / f"s_{bucket:04x}_{h.hexdigest()[:16]}.txt"
        if scache_path.exists() and shard_path.exists():
            try:
                return bucket, shard_name, int(scache_path.read_text().strip())
            except Exception:
                pass

    def body_of(start):
        return zlib.decompress(packed[start]).decode().split("\n")

    body = "\n".join(joiner.function(members, body_of) for members in buckets[bucket]) + "\n"
    body, devirt_count = devirtualize_prx_stubs(body, direct_stubs)
    refs = sorted(set(_FN_REF_RE.findall(body)))
    decls = "\n".join(f"void {r}(ppu_context* ctx);" for r in refs)
    if "vsh_aot_spin(ctx);" in body:
        decls += '\nextern "C" void vsh_aot_spin(ppu_context*);'
    shard_src = f"{shard_preamble}\n{decls}\n\n{body}"
    lifter.write_if_changed(str(shard_path), shard_src)
    if scache_path is not None:
        try:
            scache_path.write_text(f"{devirt_count}\n")
        except Exception:
            pass
    return bucket, shard_name, devirt_count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--sdk", required=True, type=Path)
    parser.add_argument("--boot-utility-elf", type=Path)
    parser.add_argument("--prx-elf", type=Path, action="append", default=[],
                        help="include an additional verified retail 4.93 PRX ELF")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--expand", type=lambda value: int(value, 0), action="append", default=[],
                        help="include direct control flow of an additional guest entry")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2,
                        help="number of parallel worker processes for lifting (default: CPU count)")
    parser.add_argument("--no-cache", action="store_true",
                        help="disable per-bucket lifted function cache")
    args = parser.parse_args()
    sys.path.insert(0, str((args.sdk / "tools").resolve()))
    from ppu_join import JUMP, Joiner
    from ppu_lifter import LiftedFunction, PPULifter, _fuse_cr, disassemble_bytes

    class CheckedLifter(PPULifter):
        def _translate(self, insn, func):
            code = super()._translate(insn, func)
            if insn.addr in self.spins:
                code, count = re.subn(r"(goto loc_[0-9A-F]+;)", r"{ vsh_aot_spin(ctx); \1 }", code)
                if count != 1:
                    raise ValueError(f"unexpected code for the spin loop at 0x{insn.addr:x}: {code}")
            # These advisory prefetches have no required architectural effect.
            if insn.mnemonic in ("nop", "dcbt", "dcbtst"):
                return code
            if not code or code.lstrip().startswith("/*"):
                return f'vsh_aot_stop(ctx, 0x{insn.addr:08x}u, "unsupported instruction");'
            return f"ctx->cia = 0x{insn.addr:08x}u; {code}"

    with args.elf.open("rb") as source:
        vsh = Image(source, VSH_SHA256)
    prx_paths = []
    if args.boot_utility_elf:
        prx_paths.append(args.boot_utility_elf)
    for path in args.prx_elf:
        if path not in prx_paths:
            prx_paths.append(path)

    constructors = constructor_targets(vsh)
    # The trace reached these helper entries through a call or an indirect branch.
    startup_entries = {
        0x09A548, 0x09B870, 0x0D3688, 0x2E2A50, 0x304118,
        0x352884, 0x352898, 0x352958,
        0x6021EC, 0x60265C, 0x602684, 0x604AB4, 0x617838,
    }
    # Follow worker startup separately so its graph cannot consume the constructor budget.
    worker_entries = {0x0C51E4, 0x352970, 0x352E2C, 0x42C864, *args.expand}
    if prx_paths:
        worker_entries.update((
            0x3688B4, 0x60DA80, 0x618A74, 0x618AA4, 0x618C5C, 0x618DC8, 0x618DF8,
            0x618E28, 0x618F08, 0x618FD4, 0x619028, 0x619050, 0x61A500, 0x624740,
            0x625C88, 0x625CDC,
        ))
    seeds = [*sorted(startup_entries), *constructors[:24]]
    blocks = discover_blocks(vsh, RANGES, seeds, 14000)
    for start in range(24, len(constructors), 40):
        blocks.extend(discover_blocks(vsh, (*RANGES, *blocks), constructors[start:start + 40], 8000))
    blocks.extend(discover_blocks(vsh, (*RANGES, *blocks), sorted(worker_entries), 12000))
    ranges = sorted([*RANGES, *blocks])
    # A discovery budget can leave a block ending mid-function. Continue those
    # real fallthroughs without displacing any code recovered in earlier passes.
    continuations = [
        end for index, (_, end) in enumerate(ranges)
        if (index + 1 == len(ranges) or end != ranges[index + 1][0])
        and branch_successors(end - 4, vsh.u32s(end - 4, 1)[0])[1]
    ]
    blocks.extend(discover_blocks(vsh, ranges, continuations, 12000))
    ranges = sorted([*RANGES, *blocks])
    vsh_ranges = ranges
    image = LiftImage(vsh)
    prepared_prx = []
    prx_entries = set()
    post_audio_entries = set()
    prx_import_slots = {}
    if prx_paths:
        from lift_prx import Prx
        vsh_exports = libraries(vsh, EXPORTS)
        providers = {
            (library["library"], int(entry["nid"], 16)): int(entry["target"], 16)
            for library in vsh_exports
            for entry in library["entries"]
            if entry["kind"] == "function"
        }
        var_providers = {
            (library["library"], int(entry["nid"], 16)): int(entry["target"], 16)
            for library in vsh_exports
            for entry in library["entries"]
            if entry["kind"] == "variable"
        }
        fn_providers = dict(providers)
        preloaded_prx = []
        for path in prx_paths:
            info = KNOWN_PRX.get(path.name)
            if not info:
                raise ValueError(f"unsupported PRX module {path.name}")
            name, _, base, expected_sha256, _ = info
            module = Prx(path)
            if expected_sha256 and hashlib.sha256(module.data).hexdigest() != expected_sha256:
                raise ValueError(f"{name} ELF differs from the retail 4.93 module")
            if len(module.loads) != 2:
                raise ValueError(f"expected text and data segments in {name}")
            data, _ = ds_relocations(module, base)
            data = bytearray(data)
            prx_fns, prx_vars = prx_exports(module, data, base)
            fn_providers.update(prx_fns)
            var_providers.update(prx_vars)
            preloaded_prx.append((path, name, module, base, data))
        total_vpatches = 0
        for path, name, module, base, data in preloaded_prx:
            total_vpatches += apply_prx_var_imports(module, data, base, var_providers, fn_providers)
            prx_import_slots.update(collect_prx_import_slots(module, data, base, fn_providers))
        print(f"Applied {total_vpatches} static PRX variable/fnptr-import patches")
        for path, _, module, _, data in preloaded_prx:
            meta, entries, budget = prepare_prx_module(image, vsh, path, Prx, providers, preloaded=(module, data))
            prepared_prx.append(meta)
            prx_entries.update(entries)
            prx_blocks = discover_blocks(image, ranges, sorted(entries), budget)
            ranges = sorted([*ranges, *prx_blocks])
        prx_continuations = [
            end for index, (_, end) in enumerate(ranges)
            if (index + 1 == len(ranges) or end != ranges[index + 1][0])
            and branch_successors(end - 4, image.u32s(end - 4, 1)[0])[1]
        ]
        ranges = sorted([*ranges, *discover_blocks(image, ranges, prx_continuations, 20000)])
        post_audio_entries = {
            0x5427EC, 0x52A988, 0x0CA630, 0x0CA654, 0x5433EC, 0x5253A0, 0x5252F8,
            0x511D90, 0x512010, 0x512498, 0x5124C4, 0x512560, 0x524940,
            0x5249A4, 0x5249F0, 0x524A14, 0x524A44, 0x524A70, 0x524AA0, 0x524D48,
            0x524E98, 0x524EA8, 0x524EB8, 0x524EE8, 0x524F18, 0x524F64, 0x524FA8,
            0x524FEC, 0x52501C, 0x525048, 0x525074, 0x5251D4,
            0x528058, 0x528C30, 0x528C5C,
        }
        post_audio = discover_blocks(vsh, ranges, sorted(post_audio_entries), 35000)
        ranges = sorted([*ranges, *post_audio])
        post_continuations = [
            end for index, (_, end) in enumerate(ranges)
            if (index + 1 == len(ranges) or end != ranges[index + 1][0])
            and branch_successors(end - 4, image.u32s(end - 4, 1)[0])[1]
        ]
        ranges = sorted([*ranges, *discover_blocks(image, ranges, post_continuations, 30000)])
        late_boot_entries = {
            0x4B3EB4, 0x541904, 0x541914, 0x541A44, 0x541AE4, 0x541B44, 0x541BA4,
            0x541C3C, 0x541CD4, 0x541DE0, 0x541E8C, 0x541F1C, 0x541FC4, 0x542070,
            0x542164, 0x542298, 0x5422E4, 0x542320, 0x5423DC, 0x5424F8, 0x5425BC,
            0x5426E8, 0x542858,
            0x0AB3E0, 0x0AB4A0, 0x0AB4DC, 0x0AB6F8, 0x0AB778, 0x0AB7D0, 0x0AB808,
            0x0ABA58, 0x0ABBE4, 0x0ABC58, 0x0AA244,
            0x5445DC, 0x54467C, 0x544730, 0x5447DC, 0x5448A4, 0x544964, 0x5449B8, 0x544A24,
            0x4B265C, 0x4B2860, 0x4B293C, 0x4B29A0, 0x4B29A4, 0x4B29A8, 0x4B29AC,
            0x4B29B0, 0x4B29D0, 0x4B29F4, 0x4B2A0C, 0x4B2A10, 0x4B2A1C, 0x4B2CE0,
            0x4B2E68, 0x4B356C, 0x4B35BC, 0x4B35CC, 0x4B39C4,
            0x541224, 0x541458, 0x5414EC, 0x541544, 0x54159C, 0x541630, 0x541798, 0x5417A8,
            0x5428EC, 0x542B54, 0x542C58, 0x542F04, 0x542FB0,
            0x51D20C, 0x51D484, 0x51D718, 0x51D9FC, 0x51DDAC, 0x51E178, 0x51E450,
            0x51E784, 0x51ED3C, 0x51EFCC,
            0x6259DC, 0x6259E8, 0x625A08, 0x625A28, 0x625A3C, 0x625A50, 0x625A70,
            0x625A84, 0x625A98, 0x625AAC, 0x625AB8, 0x625AC4, 0x625AD0, 0x625ADC,
            0x625AE8, 0x625AF4, 0x625B00, 0x625B0C, 0x625B18, 0x625B24, 0x625B30,
            0x625B3C, 0x625B48, 0x625B54, 0x625B60, 0x625B6C, 0x625B7C, 0x625BB4,
            0x625BE4, 0x625C14, 0x625C20, 0x625C54, 0x625D74, 0x625D80, 0x625D8C,
            0x625DC8, 0x625EEC, 0x625F00, 0x625F14, 0x625F70, 0x625FCC, 0x626010,
            0x51A638, 0x51A6CC, 0x51A6F4, 0x51A71C, 0x51A730, 0x51A754, 0x51A798,
            0x51A7DC, 0x51A820, 0x51A864, 0x51A8A8, 0x51A8D8, 0x51A910, 0x51A980,
            0x51A9A4, 0x51AA10, 0x51AC28, 0x51ACA4, 0x51AFEC, 0x51B408, 0x51B5B8,
            0x51B84C, 0x51BB7C, 0x51BC5C, 0x51BD3C, 0x51C0E4, 0x51C1E4, 0x51C5B4,
            0x51C6D4, 0x51C7F4, 0x51C81C, 0x51CB04, 0x51CD94,
            0x545970, 0x545A64, 0x545AC0, 0x545B30, 0x545BD8, 0x545C44, 0x545D04,
            0x545DA0, 0x545DAC, 0x545DB4, 0x546250, 0x546308, 0x546314, 0x546658,
            0x546708, 0x5468C8, 0x546908, 0x5469A8, 0x5469B0, 0x5469B8, 0x5469C0,
            0x546A08, 0x546ACC, 0x546AD4, 0x546ADC, 0x546AE4, 0x546AEC, 0x546AF4,
            0x546B74, 0x546BF8, 0x546C4C, 0x546CEC, 0x546D2C, 0x548968, 0x548978,
            0x548998, 0x5489B8, 0x548D28, 0x548EF8, 0x548F6C, 0x0A2F30,
        }
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(late_boot_entries), 60000, walk_fixed=True)])
        covered = Marks(ranges)
        unresolved_vsh = sorted({
            target for s, e in ranges if s < 0x01000000
            for a in range(s, e, 4)
            for target in (branch_successors(a, vsh.u32s(a, 1)[0])[0],)
            if target is not None and target not in covered
        })
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, unresolved_vsh, 40000, walk_fixed=True)])
        covered = Marks(ranges)
        xreg_cont = sorted({
            e for s, e in ranges if 0x500000 <= s < 0x560000
            and e not in covered
            and branch_successors(e - 4, vsh.u32s(e - 4, 1)[0])[1]
        })
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, xreg_cont, 30000, walk_fixed=True)])
        xreg_post_entries = {
            0x51F260, 0x51F4F0, 0x51F7B8, 0x51FA48, 0x51FD30,
            0x52002C, 0x520328, 0x5206F4, 0x52096C, 0x520D98,
            0x0A81DC,
            0x0A219C, 0x0A21AC, 0x0A22B4, 0x0A22DC, 0x0A2344, 0x0A24F0, 0x0A2510,
            0x0A2550, 0x0A25B4, 0x0A25E0, 0x0A260C, 0x0A26B0, 0x0A2718, 0x0A2864,
            0x0A2910, 0x0A29F4, 0x0A2CCC, 0x0A2CD4, 0x0A2D3C, 0x0A2D7C, 0x0A2EC0,
            0x0A2FB4,
            0x0B0DB4, 0x0B0E30, 0x0B0E4C, 0x0B0E54, 0x0B0E7C, 0x0B0F1C, 0x0B0F2C,
            0x0B0F40, 0x0B0F54,
            0x0BBD88, 0x0BBD90, 0x0BBD98, 0x0BBDAC, 0x0BBDB4,
        }
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(xreg_post_entries), 45000, walk_fixed=True)])
        covered = Marks(ranges)
        libc_cont = sorted({
            e for s, e in ranges if 0x090000 <= s < 0x0d0000
            and e not in covered
            and branch_successors(e - 4, vsh.u32s(e - 4, 1)[0])[1]
        })
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, libc_cont, 30000, walk_fixed=True)])
        covered = Marks(ranges)
        vsh_main_cont = sorted({0x0183AC} | {
            e for s, e in ranges if 0x010000 <= s < 0x040000
            and e not in covered
            and branch_successors(e - 4, vsh.u32s(e - 4, 1)[0])[1]
        })
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, vsh_main_cont, 35000, walk_fixed=True)])
        vsh_subsys_entries = {
            0x44C028, 0x44C0A0, 0x44C10C, 0x44C118, 0x44C140, 0x44C168, 0x44C190,
            0x44C1B8, 0x44C1E4, 0x44CB48, 0x44CB78, 0x44CB98, 0x44CBD8, 0x44CC08,
            0x44CC38, 0x44CC58, 0x44CC98, 0x44CCC8, 0x44CCF8, 0x44CD18, 0x44CD58,
            0x47D40C, 0x47D414, 0x47D41C, 0x47D424, 0x47D42C, 0x47D434, 0x47D43C,
            0x47D444, 0x47D44C, 0x47D454, 0x47D45C, 0x47D464, 0x47D46C, 0x47D474,
            0x47D47C, 0x544B30, 0x48F140, 0x48ED8C,
            0x0AA008, 0x0AA0B8, 0x0AA148, 0x0AA1B8, 0x0AA2C8, 0x0AA344, 0x0AA380,
            0x0AA40C, 0x0AA49C, 0x0AA510, 0x0AA580, 0x0AA5F8, 0x0AA668, 0x0AA6C4,
        }
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(vsh_subsys_entries), 40000, walk_fixed=True)])
        avset_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x5DA000 <= code < 0x5E8000 and code % 4 == 0:
                    avset_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(avset_entries), 60000, walk_fixed=True)])
        video_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x5D0000 <= code < 0x5DA000 and code % 4 == 0:
                    video_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(video_entries), 50000, walk_fixed=True)])
        av_post_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x470000 <= code < 0x490000 and code % 4 == 0:
                    av_post_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(av_post_entries), 120000, walk_fixed=True)])
        hid_sys_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x450000 <= code < 0x470000 and code % 4 == 0:
                    hid_sys_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(hid_sys_entries), 180000, walk_fixed=True)])
        vsh_core_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x440000 <= code < 0x450000 and code % 4 == 0:
                    vsh_core_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(vsh_core_entries), 120000, walk_fixed=True)])
        vsh_index_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x0c0000 <= code < 0x100000 and code % 4 == 0:
                    vsh_index_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(vsh_index_entries), 160000, walk_fixed=True)])
        vsh_boot2_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x080000 <= code < 0x0c0000 and code % 4 == 0:
                    vsh_boot2_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(vsh_boot2_entries), 120000, walk_fixed=True)])
        paf_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x400000 <= code < 0x440000 and code % 4 == 0:
                    paf_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(paf_entries), 200000, walk_fixed=True)])
        gcm_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x010000 <= code < 0x080000 and code % 4 == 0:
                    gcm_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(gcm_entries), 240000, walk_fixed=True)])
        paf_ui_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x180000 <= code < 0x1c0000 and code % 4 == 0:
                    paf_ui_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(paf_ui_entries), 160000, walk_fixed=True)])
        paf_text_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x380000 <= code < 0x400000 and code % 4 == 0:
                    paf_text_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(paf_text_entries), 260000, walk_fixed=True)])
        sysutil_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x560000 <= code < 0x650000 and code % 4 == 0:
                    sysutil_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(sysutil_entries), 280000, walk_fixed=True)])
        paf_rco_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x300000 <= code < 0x380000 and code % 4 == 0:
                    paf_rco_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(paf_rco_entries), 240000, walk_fixed=True)])
        mms_db_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x490000 <= code < 0x560000 and code % 4 == 0:
                    mms_db_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(mms_db_entries), 320000, walk_fixed=True)])
        np_entries = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and 0x200000 <= code < 0x300000 and code % 4 == 0:
                    np_entries.add(code)
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(np_entries), 360000, walk_fixed=True)])
        # Every other function that has a descriptor can be called through it, in whatever order threads run.
        code_start, code_end = next((start, end) for start, end in vsh.executable_sections if start <= 0x200000 < end)
        rest = set()
        for _, seg_data in vsh.segments:
            for off in range(0, len(seg_data) - 7, 4):
                code, toc = struct.unpack_from(">II", seg_data, off)
                if toc == 0x6f5558 and code_start <= code < code_end and code % 4 == 0:
                    rest.add(code)
        np_entries |= rest
        ranges = sorted([*ranges, *discover_blocks(vsh, ranges, sorted(rest), 1000000, walk_fixed=True)])
        covered = Marks(ranges)
        all_cont = sorted({
            e for s, e in ranges
            if e not in covered
            and any(es <= e and e + 4 <= ee for es, ee in image.executable_sections)
            and branch_successors(e - 4, image.u32s(e - 4, 1)[0])[1]
        })
        ranges = sorted([*ranges, *discover_blocks(image, ranges, all_cont, 4000000, walk_fixed=True)])
    else:
        late_boot_entries = set()
        xreg_post_entries = set()
        vsh_subsys_entries = set()
        avset_entries = set()
        video_entries = set()
        av_post_entries = set()
        hid_sys_entries = set()
        vsh_core_entries = set()
        vsh_index_entries = set()
        vsh_boot2_entries = set()
        paf_entries = set()
        gcm_entries = set()
        paf_ui_entries = set()
        paf_text_entries = set()
        sysutil_entries = set()
        paf_rco_entries = set()
        mms_db_entries = set()
        np_entries = set()
    lifter = CheckedLifter()
    lifter.function_entries = {start for start, _ in ranges}
    lifter.spins = set()
    joined = []
    for start, end in sorted(ranges):
        if joined and start <= joined[-1][1]:
            joined[-1][1] = max(joined[-1][1], end)
        else:
            joined.append([start, end])
    for start, end in joined:
        lifter.spins |= spin_branches(disassemble_bytes(image.read(start, end - start), start))

    class Packed(LiftedFunction):
        """A function whose C is kept compressed until it is written."""

        @property
        def body_lines(self):
            return zlib.decompress(self.packed).decode().split("\n") if self.packed else []

    successors, packed = {}, {}
    best_end = {}
    ft_meta = {}

    def lift(start, end):
        function = lifter.lift_function(disassemble_bytes(image.read(start, end - start), start), start, end)
        _, follows, _ = branch_successors(end - 4, image.u32s(end - 4, 1)[0])
        ft = end if follows else 0
        function.fallthrough_to = ft
        lines = vars(function).pop("body_lines")
        has_ft = bool(ft and ft in lifter.function_entries)
        succ, packed_bytes = _format_lifted_body(lines, ft, has_ft, _fuse_cr, JUMP)
        function.packed = b""
        function.__class__ = Packed
        if end > best_end.get(start, -1):
            best_end[start] = end
            successors[start] = succ
            packed[start] = packed_bytes
            if ft:
                ft_meta[start] = (ft, has_ft)
            else:
                ft_meta.pop(start, None)

    cache_dir = None if args.no_cache else (args.output / ".lift_cache")
    cache_version = LIFT_CACHE_VERSION if cache_dir else ""
    if cache_dir is not None:
        cache_dir.mkdir(parents=True, exist_ok=True)

    range_buckets = {}
    for start, end in ranges:
        range_buckets.setdefault(start >> 18, []).append((start, end))

    spins_by_bucket = {}
    for addr in lifter.spins:
        spins_by_bucket.setdefault(addr >> 18, []).append(addr)

    global _FORK_LIFT_CTX
    _FORK_LIFT_CTX = (CheckedLifter, disassemble_bytes, _fuse_cr, JUMP, image, lifter.function_entries, lifter.spins)

    cache_hits = 0
    jobs_todo = []
    bucket_results = {}
    for bucket in sorted(range_buckets):
        branges = range_buckets[bucket]
        cpath = None
        if cache_dir is not None:
            h = hashlib.sha256()
            h.update(cache_version.encode())
            h.update(struct.pack(">I", bucket))
            for s, e in branges:
                h.update(struct.pack(">II", s, e))
                h.update(image.read(s, e - s))
            for sp in sorted(spins_by_bucket.get(bucket, ())):
                h.update(struct.pack(">I", sp))
            cpath = cache_dir / f"b_{bucket:04x}_{h.hexdigest()[:16]}.pkl"
            if cpath.exists():
                try:
                    with cpath.open("rb") as cf:
                        bucket_results[bucket] = pickle.load(cf)
                    cache_hits += 1
                    continue
                except Exception:
                    pass
        jobs_todo.append((bucket, branges, str(cpath) if cpath is not None else None))

    if jobs_todo:
        use_fork = (args.jobs > 1 and len(jobs_todo) > 1 and os.name == "posix")
        if use_fork:
            ctx = multiprocessing.get_context("fork")
            with ctx.Pool(processes=min(args.jobs, len(jobs_todo))) as pool:
                for bucket, res in pool.imap_unordered(_lift_bucket_worker, jobs_todo):
                    bucket_results[bucket] = res
        else:
            for item in jobs_todo:
                bucket, res = _lift_bucket_worker(item)
                bucket_results[bucket] = res

    if cache_dir is not None:
        print(f"Lift cache: {cache_hits} bucket hits, {len(jobs_todo)} lifted ({args.jobs} jobs).", flush=True)

    for bucket in sorted(range_buckets):
        records, b_calls, b_branches = bucket_results[bucket]
        lifter.call_targets |= b_calls
        lifter.branch_targets |= b_branches
        for name, start_addr, end_addr, ft, has_ft, succ, packed_bytes in records:
            fn = Packed.__new__(Packed)
            fn.name = name
            fn.start_addr = start_addr
            fn.end_addr = end_addr
            fn.calls = []
            fn.fallthrough_to = ft
            fn.packed = b""
            lifter.functions.append(fn)
            if end_addr > best_end.get(start_addr, -1):
                best_end[start_addr] = end_addr
                successors[start_addr] = succ
                packed[start_addr] = packed_bytes
                if ft:
                    ft_meta[start_addr] = (ft, has_ft)
                else:
                    ft_meta.pop(start_addr, None)
    from bisect import bisect_right
    sorted_ranges = sorted(ranges)
    range_starts = [s for s, _ in sorted_ranges]
    refs_from_host = (startup_entries | worker_entries | prx_entries | post_audio_entries | late_boot_entries
                      | xreg_post_entries | vsh_subsys_entries | avset_entries | video_entries | av_post_entries
                      | hid_sys_entries | vsh_core_entries | vsh_index_entries | vsh_boot2_entries | paf_entries | gcm_entries
                      | paf_ui_entries | paf_text_entries | sysutil_entries | paf_rco_entries | mms_db_entries | np_entries | {0x60c710, 0x10390})  # where the runtime starts, and goes on
    while True:
        emitted = {function.start_addr for function in lifter.functions}
        continuations = {
            function.fallthrough_to for function in lifter.functions if function.fallthrough_to
        }
        refs = (lifter.call_targets | lifter.branch_targets | continuations | refs_from_host) - emitted
        entries = []
        for target in sorted(refs):
            idx = bisect_right(range_starts, target) - 1
            if idx >= 0:
                start, end = sorted_ranges[idx]
                if start < target < end:
                    entries.append((target, end))
        if not entries:
            break
        for start, end in entries:
            lift(start, end)

    emitted = {function.start_addr for function in lifter.functions}
    missing = sorted((lifter.call_targets | lifter.branch_targets) - emitted)
    header = lifter.emit_header()
    # The runtime's own memory access, in place of the lifter's.
    header, count = re.subn(
        r"/\* Memory access helpers \(provided by runtime\) \*/.*?(?=/\* Syscall handler \*/)",
        '#include "guest_access.h"\n\n', header, count=1, flags=re.S)
    header, tail = re.subn(
        r"\n\} ppu_context;", "\n    void   (*tail)(struct ppu_context *); /* continues after a return, or null */"
        "\n} ppu_context;", header, count=1)
    if count != 1 or tail != 1:
        raise ValueError("unexpected header from the lifter")

    # The C of all functions is about 2 GB, so it is made one function at a time and kept compressed.
    functions = lifter._emit_functions()
    by_start = {function.start_addr: function for function in functions}
    # Reconcile any rare fallthrough whose target was added during the continuation loop.
    for start_addr, (ft, had_ft) in ft_meta.items():
        now_ft = ft in by_start
        if now_ft != had_ft and start_addr in packed:
            text = zlib.decompress(packed[start_addr]).decode()
            old_line = (f"        {{ g_trampoline_fn = (void(*)(void*))func_{ft:08X}; return; }}"
                        if had_ft else f'        vsh_aot_stop(ctx, 0x{ft:08X}u, "unlifted continuation");')
            new_line = (f"        {{ g_trampoline_fn = (void(*)(void*))func_{ft:08X}; return; }}"
                        if now_ft else f'        vsh_aot_stop(ctx, 0x{ft:08X}u, "unlifted continuation");')
            if text.endswith(old_line):
                text = text[:-len(old_line)] + new_line
                successors[start_addr] = {int(target, 16) for target in JUMP.findall(text)}
                packed[start_addr] = zlib.compress(text.encode(), 1)
    tables = {function.end_addr - 4: jtable_targets(image, function.end_addr - 4) for function in functions
              if image.u32s(function.end_addr - 4, 1)[0] == 0x4e800420}
    # Any word that is the address of a block may be a pointer to code.
    addressed = refs_from_host | lifter.call_targets
    for data in [*(data for _, data in vsh.segments), *(data for _, data in image.modules)]:
        addressed |= by_start.keys() & set(struct.unpack(f">{len(data) // 4}I", bytes(data[:len(data) & ~3])))
    joiner = Joiner({function.start_addr: function.end_addr for function in functions},
                    successors, lifter.call_targets, addressed, tables)

    buckets = {}
    for members in joiner.groups.values():
        buckets.setdefault(members[0] >> 18, []).append(members)
    preamble = "\n".join(lifter._preamble_lines())
    preamble, count = re.subn(
        r"/\* Each lifted function opens with PPU_MM_SNAP.*?(?=/\* Rotate helpers \*/)", "", preamble, count=1, flags=re.S)
    preamble, drains = re.subn(
        r"#define DRAIN_TRAMPOLINE\(ctx\).*?while\(0\)\n",
        "#define DRAIN_TRAMPOLINE(ctx) while (ctx->tail) { const auto next = ctx->tail; ctx->tail = nullptr; next(ctx); }\n",
        preamble, count=1, flags=re.S)
    preamble = preamble.replace('extern "C" uint8_t* vm_base;', "")
    if count != 1 or drains != 1:
        raise ValueError("unexpected preamble from the lifter")
    preamble = _adapt_code(preamble.replace(
        '#include "ppu_recomp.h"',
        '#include "ppu_recomp.h"\n#include "vsh_aot.h"\n#include "vsh_prx.h"\n'
        'extern "C" [[noreturn]] void vsh_aot_stop(ppu_context*, uint64_t, const char*);\n',
        1,
    ))
    table = "\n".join(
        f'void func_{target:08X}(ppu_context* ctx) {{ '
        f'vsh_aot_stop(ctx, 0x{target:08x}u, "unlifted branch target"); }}'
        for target in missing
    ) + "\n"
    checks = [
        f"        {{0x{start:08x}u, 0x{end-start:x}u, "
        f"UINT64_C(0x{fingerprint(image.read(start, end-start)):016x})}},"
        for start, end in vsh_ranges
    ]
    table += '\nextern "C" bool vsh_aot_verify_image(guest_image* image) {\n'
    table += '    static constexpr struct { uint32_t address, size; uint64_t hash; } ranges[] = {\n'
    table += "\n".join(checks) + "\n    };\n"
    table += (
        "    for (const auto &range : ranges)\n"
        "        if (!guest_match_code(image, range.address, range.size, range.hash))\n"
        "            return false;\n"
        "    return true;\n}\n"
    )
    args.output.mkdir(parents=True, exist_ok=True)
    hdr_split = header.find("\nvoid func_")
    header_base = header[:hdr_split] + "\n" if hdr_split != -1 else header
    lifter.write_if_changed(str(args.output / "ppu_recomp_base.h"), header_base)

    shards_dir = args.output / "shards"
    shards_dir.mkdir(parents=True, exist_ok=True)
    shard_preamble = preamble.replace('#include "ppu_recomp.h"', '#include "ppu_recomp_base.h"', 1)

    direct_stubs = {}
    for slot_addr, opd_addr in prx_import_slots.items():
        try:
            target_code, target_toc = image.u32s(opd_addr, 2)
        except Exception:
            continue
        if target_code in joiner.entries and target_code not in HOOKED_PRX_TARGETS:
            direct_stubs[slot_addr] = (target_code, target_toc)

    preamble_hash = hashlib.sha256(shard_preamble.encode()).digest()
    sh = hashlib.sha256()
    for slot_addr in sorted(direct_stubs):
        tc, tt = direct_stubs[slot_addr]
        sh.update(struct.pack(">III", slot_addr, tc, tt))
    stubs_hash = sh.digest()

    global _FORK_SHARD_CTX
    _FORK_SHARD_CTX = (joiner, packed, buckets, direct_stubs, shard_preamble, shards_dir, cache_dir, preamble_hash, stubs_hash, lifter)
    sorted_buckets = sorted(buckets)
    shard_names = {}
    total_devirt = 0
    if args.jobs > 1 and len(sorted_buckets) > 1 and os.name == "posix":
        ctx = multiprocessing.get_context("fork")
        with ctx.Pool(processes=min(args.jobs, len(sorted_buckets))) as pool:
            for b, sname, dcount in pool.imap_unordered(_emit_shard_worker, sorted_buckets):
                shard_names[b] = sname
                total_devirt += dcount
    else:
        for b in sorted_buckets:
            _, sname, dcount = _emit_shard_worker(b)
            shard_names[b] = sname
            total_devirt += dcount
    _FORK_SHARD_CTX = None
    manifest = [shard_names[b] for b in sorted_buckets]
    if total_devirt:
        print(f"Devirtualized {total_devirt} PRX import stubs to direct C++ calls.", flush=True)

    # Every function's address, for calls through pointers, in parts that a compiler can hold.
    parts = {}
    for entry in sorted(joiner.entries):
        parts.setdefault(entry >> 21, []).append(entry)
    listed = "\n".join(f"extern const vsh_function vsh_functions_{part:02x}[];" for part in sorted(parts))
    for part in sorted(parts):
        entries = "\n".join(f"void func_{entry:08X}(ppu_context*);" for entry in parts[part]), "\n".join(
            f"    {{0x{entry:08x}u, func_{entry:08X}}}," for entry in parts[part])
        table_name = f"table_{part:02x}.cpp"
        lifter.write_if_changed(str(shards_dir / table_name), (
            f'#include "ppu_recomp_base.h"\n#include "vsh_aot.h"\n\n{entries[0]}\n\n'
            f"extern const vsh_function vsh_functions_{part:02x}[];\n"
            f"const vsh_function vsh_functions_{part:02x}[] = {{\n{entries[1]}\n    {{0, nullptr}},\n}};\n"))
        manifest.append(table_name)
    table_src = (f"{shard_preamble}\n{listed}\n"
                 "extern const vsh_function *const vsh_function_tables[];\n"
                 "const vsh_function *const vsh_function_tables[] = {\n"
                 + "".join(f"    vsh_functions_{part:02x},\n" for part in sorted(parts)) + f"    nullptr,\n}};\n\n{table}")
    lifter.write_if_changed(str(shards_dir / "shard_table.cpp"), table_src)
    manifest.append("shard_table.cpp")
    lifter.write_if_changed(str(shards_dir / "manifest.txt"), "\n".join(manifest) + "\n")
    keep = set(manifest) | {"manifest.txt"}
    for stale in shards_dir.iterdir():
        if stale.name not in keep and stale.suffix == ".cpp":
            stale.unlink()

    blob = args.output / "prx_images.bin"
    source, contents = prx_images_source(prepared_prx, blob)
    blob.write_bytes(contents)
    lifter.write_if_changed(str(args.output / "prx_images.cpp"), source)
    print(f"Read {len(constructors)} constructor descriptors and recovered {len(blocks)} basic blocks.")
    print(f"Lifted {len(emitted)} VSH functions into {len(manifest)} shards, with {len(missing)} unresolved branch targets tracked.")


if __name__ == "__main__":
    main()
