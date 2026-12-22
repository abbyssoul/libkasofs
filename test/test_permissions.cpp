/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
/*******************************************************************************
 * KasoFS Unit Test Suit
 *	@file test/test_permissions.cpp
 *	@brief		Test suit for KasoFS::Credentials
 ******************************************************************************/
#include "kasofs/permissions.hpp"    // Class being tested.

#include <gtest/gtest.h>


using namespace kasofs;
using namespace Solace;


TEST(TestVfsFileMode, modeEquality) {
	// -rwx------ / 0700
	EXPECT_EQ(0700, FileMode{0700});

	EXPECT_TRUE(FileMode(FileTypeMask::Dir, 0700).isDirectory());
	EXPECT_TRUE(FileMode(FileTypeMask::File, 0700).isFile());
}


TEST(TestVfsPermissions, rwx_000_000) {
    // -rwx------ / 0700
    EXPECT_TRUE(FilePermissions{0700}.user().isReadable());
    EXPECT_TRUE(FilePermissions{0700}.user().isWritable());
    EXPECT_TRUE(FilePermissions{0700}.user().isExecutable());

    EXPECT_FALSE(FilePermissions{0700}.group().isReadable());
    EXPECT_FALSE(FilePermissions{0700}.group().isWritable());
    EXPECT_FALSE(FilePermissions{0700}.group().isExecutable());

    EXPECT_FALSE(FilePermissions{0700}.others().isReadable());
    EXPECT_FALSE(FilePermissions{0700}.others().isWritable());
    EXPECT_FALSE(FilePermissions{0700}.others().isExecutable());
}

TEST(TestVfsPermissions, rwx_rwx_000) {
    // -rwxrwx--- / 0770
    EXPECT_TRUE(FilePermissions{0770}.user().isReadable());
    EXPECT_TRUE(FilePermissions{0770}.user().isWritable());
    EXPECT_TRUE(FilePermissions{0770}.user().isExecutable());

    EXPECT_TRUE(FilePermissions{0770}.group().isReadable());
    EXPECT_TRUE(FilePermissions{0770}.group().isWritable());
    EXPECT_TRUE(FilePermissions{0770}.group().isExecutable());

    EXPECT_FALSE(FilePermissions{0770}.others().isReadable());
    EXPECT_FALSE(FilePermissions{0770}.others().isWritable());
    EXPECT_FALSE(FilePermissions{0770}.others().isExecutable());
}


TEST(TestVfsPermissions, r_x_r_x_r_x) {
    // -r-xr-xr-x / 0555
    EXPECT_TRUE(FilePermissions{0555}.user().isReadable());
    EXPECT_FALSE(FilePermissions{0555}.user().isWritable());
    EXPECT_TRUE(FilePermissions{0555}.user().isExecutable());

    EXPECT_TRUE(FilePermissions{0555}.group().isReadable());
    EXPECT_FALSE(FilePermissions{0555}.group().isWritable());
    EXPECT_TRUE(FilePermissions{0555}.group().isExecutable());

    EXPECT_TRUE(FilePermissions{0555}.others().isReadable());
    EXPECT_FALSE(FilePermissions{0555}.others().isWritable());
    EXPECT_TRUE(FilePermissions{0555}.others().isExecutable());
}




TEST(TestVfsPermissions, constructor) {
    EXPECT_EQ(FilePermissions(Permissions{Permissions::WRITE}, Permissions{0}, Permissions{0}), FilePermissions{0200});
    EXPECT_EQ(FilePermissions(Permissions{Permissions::READ}, Permissions{0}, Permissions{0}), FilePermissions{0400});
    EXPECT_EQ(FilePermissions(Permissions{Permissions::READ | Permissions::WRITE}, Permissions{0}, Permissions{0}),
              FilePermissions{0600});

    EXPECT_EQ(FilePermissions(Permissions{0}, Permissions{0}, Permissions{Permissions::WRITE}), FilePermissions{0002});
    EXPECT_EQ(FilePermissions(Permissions{Permissions::READ}, Permissions{0}, Permissions{Permissions::READ}),
              FilePermissions{0404});
    EXPECT_EQ(FilePermissions(Permissions{Permissions::WRITE},
                              Permissions{Permissions::READ | Permissions::WRITE},
                              Permissions{Permissions::EXEC}),
              FilePermissions{0261});
}


TEST(TestVfsPermissions, can) {
    EXPECT_TRUE(FilePermissions{0555}.group().can(Permissions::READ | Permissions::EXEC));
    EXPECT_FALSE(FilePermissions{0555}.group().can(Permissions::READ | Permissions::WRITE));

	EXPECT_TRUE(canUserPerformAction(User{0, 1}, FilePermissions{0666}, User{2, 3}, Permissions::READ));
	EXPECT_TRUE(canUserPerformAction(User{0, 1}, FilePermissions{0666}, User{2, 3}, Permissions::WRITE));
	EXPECT_TRUE(canUserPerformAction(User{0, 1}, FilePermissions{0666}, User{2, 3},
									 Permissions::READ | Permissions::WRITE));

	EXPECT_FALSE(canUserPerformAction(User{0, 1}, FilePermissions{0600}, User{2, 1}, Permissions::READ));
	EXPECT_FALSE(canUserPerformAction(User{0, 1}, FilePermissions{0600}, User{2, 1}, Permissions::WRITE));

	EXPECT_TRUE(canUserPerformAction(User{0, 1}, FilePermissions{0660}, User{2, 1}, Permissions::READ));
	EXPECT_TRUE(canUserPerformAction(User{0, 1}, FilePermissions{0660}, User{2, 1}, Permissions::WRITE));

	EXPECT_FALSE(canUserPerformAction(User{0, 1}, FilePermissions{0660}, User{2, 3}, Permissions::READ));
	EXPECT_FALSE(canUserPerformAction(User{0, 1}, FilePermissions{0660}, User{2, 3}, Permissions::READ));
}
