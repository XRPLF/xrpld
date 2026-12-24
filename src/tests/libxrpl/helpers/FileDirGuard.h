#pragma once

#include <tests/libxrpl/helpers/DirGuard.h>

#include <xrpl/basics/contract.h>

#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace xrpl::test {

/**
 * Write a file in a directory, and remove the file and the directory when
 * done.
 *
 * The guard removes the file even if it did not write the file. A problem
 * found during removal goes to std::cerr.
 */
class FileDirGuard : public DirGuard
{
protected:
    Path const file_;
    bool created_ = false;

public:
    /**
     * Remove the file. The base class then removes the directory.
     */
    ~FileDirGuard()
    {
        try
        {
            if (std::filesystem::exists(file_))
            {
                std::filesystem::remove(file_);
            }
            else if (created_)
            {
                std::cerr << "Expected " << file_.string() << " to be an existing file.\n";
            }
        }
        catch (std::exception const& e)
        {
            // A destructor must not throw, so report the error and go on.
            std::cerr << "Error in ~FileDirGuard: " << e.what() << '\n';
        }
    }

    /**
     * Create the directory, and write the file in it.
     *
     * @param subDir Directory to create, as for DirGuard.
     * @param file File to write. A relative path is relative to the directory.
     * @param contents Text to write to the file.
     * @param useCounter Append a number that is unique in this process to the
     * directory name.
     * @param create Write the file. If false, only the file name is reserved.
     *
     * @throws std::runtime_error if the file already exists.
     */
    FileDirGuard(
        Path subDir,
        Path file,
        std::string const& contents,
        bool useCounter = true,
        bool create = true)
        : DirGuard(std::move(subDir), useCounter)
        , file_(file.is_absolute() ? file : subdir() / file)
    {
        if (std::filesystem::exists(file_))
            Throw<std::runtime_error>("Refusing to overwrite existing file: " + file_.string());

        if (create)
        {
            std::ofstream o(file_.string());
            o << contents;
            created_ = true;
        }
    }

    FileDirGuard(FileDirGuard const&) = delete;
    FileDirGuard&
    operator=(FileDirGuard const&) = delete;

    /**
     * Get the file.
     *
     * @return Path of the file.
     */
    [[nodiscard]] Path const&
    file() const
    {
        return file_;
    }

    /**
     * Check whether the file exists now.
     *
     * @return True if the file exists.
     */
    [[nodiscard]] bool
    fileExists() const
    {
        return std::filesystem::exists(file_);
    }
};

}  // namespace xrpl::test
